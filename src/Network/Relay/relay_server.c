//
// Created by victor on 5/16/26.
//

#include "relay_server.h"
#include "../msquic_singleton.h"
#include "../stream_framer.h"
#include "../wire.h"
#include "../../Util/allocator.h"
#include "../../Util/log.h"
#include "../peer_verify.h"
#include "../../Util/atomic_compat.h"

#ifdef HAS_MSQUIC

#include <msquic.h>
#include <string.h>
#include <poll-dancer/poll-dancer.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

// --- Stream context: wraps server + client pointers for QUIC callbacks ---

typedef struct relay_stream_context_t {
  relay_server_t* server;
  relay_client_entry_t* client;
} relay_stream_context_t;

// --- Destroy stack for deferred pd_watcher cleanup ---

static void _destroy_stack_init(relay_server_t* server) {
  server->destroy_lock = platform_mutex_create();
  server->destroy_head = NULL;
}

static void PLATFORM_UNUSED _destroy_stack_push(relay_server_t* server, pd_watcher_t* watcher) {
  relay_destroy_node_t* node = get_clear_memory(sizeof(relay_destroy_node_t));
  if (node == NULL) {
    log_error("relay: failed to allocate destroy stack node");
    pd_watcher_destroy(watcher);
    return;
  }
  node->watcher = watcher;
  platform_mutex_lock(server->destroy_lock);
  node->next = server->destroy_head;
  server->destroy_head = node;
  platform_mutex_unlock(server->destroy_lock);
  pd_loop_async_send(server->loop, NULL);
}

static void _destroy_stack_drain(relay_server_t* server) {
  relay_destroy_node_t* node;
  platform_mutex_lock(server->destroy_lock);
  node = server->destroy_head;
  server->destroy_head = NULL;
  platform_mutex_unlock(server->destroy_lock);
  while (node != NULL) {
    relay_destroy_node_t* next = node->next;
    pd_watcher_destroy(node->watcher);
    free(node);
    node = next;
  }
}

static void _destroy_stack_destroy(relay_server_t* server) {
  _destroy_stack_drain(server);
  platform_mutex_destroy(server->destroy_lock);
}

// --- Client management ---

static relay_client_entry_t* _relay_find_client_by_endpoint(
    relay_server_t* server, uint32_t endpoint_id) {
  for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
    if (server->clients[index].active &&
        server->clients[index].endpoint_id == endpoint_id) {
      return &server->clients[index];
    }
  }
  return NULL;
}

static void _relay_remove_client(relay_server_t* server, relay_client_entry_t* client) {
  (void)server;
  if (client == NULL) return;
  client->active = 0;
  if (client->framer != NULL) {
    stream_framer_destroy(client->framer);
    client->framer = NULL;
  }
  client->connection = NULL;
  client->stream = NULL;
  client->endpoint_id = 0;
}

// --- Send helper: allocates QUIC_BUFFER + framed data, sends on stream ---

typedef struct relay_send_context_t {
  QUIC_BUFFER buffer;
  uint8_t* framed_data;
} relay_send_context_t;

static void _relay_send_complete(void* client_context) {
  relay_send_context_t* ctx = (relay_send_context_t*)client_context;
  if (ctx != NULL) {
    free(ctx->framed_data);
    free(ctx);
  }
}

static QUIC_STATUS _relay_send_on_stream(
    relay_server_t* server, HQUIC stream, const uint8_t* data, size_t data_len) {
  size_t framed_len = 0;
  /* stream_frame_encode rejects data_len > STREAM_FRAMER_MAX_FRAME_SIZE (2 MB).
     The relay re-wraps the received message in a RELAY_RECEIVED envelope
     (~10 bytes of CBOR overhead) before this call, so a received payload at
     exactly the 2 MB cap would be rejected here after re-wrapping. Blocks are
     <= 128 KB, so this is a boundary edge case only; the failure is logged
     below as QUIC_STATUS_OUT_OF_MEMORY. See audit #3. */
  uint8_t* framed = stream_frame_encode(data, data_len, &framed_len);
  if (framed == NULL) {
    log_error("relay: failed to frame message for stream send");
    return QUIC_STATUS_OUT_OF_MEMORY;
  }

  relay_send_context_t* send_ctx = get_clear_memory(sizeof(relay_send_context_t));
  if (send_ctx == NULL) {
    free(framed);
    return QUIC_STATUS_OUT_OF_MEMORY;
  }
  send_ctx->framed_data = framed;
  send_ctx->buffer.Buffer = framed;
  send_ctx->buffer.Length = (uint32_t)framed_len;

  QUIC_STATUS status = server->msquic->StreamSend(
      stream, &send_ctx->buffer, 1, QUIC_SEND_FLAG_NONE, send_ctx);
  if (QUIC_FAILED(status)) {
    log_error("relay: StreamSend failed: 0x%x", status);
    free(framed);
    free(send_ctx);
  }
  return status;
}

// --- Address formatting for logging ---

/* Format a QUIC_ADDR as "ip:port" for logging. v4-mapped v6 collapses to
   dotted-quad so both families read naturally. */
static void _format_quic_addr(const QUIC_ADDR* addr, char* buf, size_t buf_len) {
  if (buf == NULL || buf_len == 0) return;
  buf[0] = '\0';
  if (addr == NULL) return;
  QUIC_ADDRESS_FAMILY family = QuicAddrGetFamily(addr);
  if (family == QUIC_ADDRESS_FAMILY_INET) {
    uint8_t* ip = (uint8_t*)&addr->Ipv4.sin_addr.s_addr;
    snprintf(buf, buf_len, "%u.%u.%u.%u:%u",
             ip[0], ip[1], ip[2], ip[3], (unsigned)ntohs(addr->Ipv4.sin_port));
  } else if (family == QUIC_ADDRESS_FAMILY_INET6) {
    /* v4-mapped collapses to the dotted-quad form. */
    if (IN6_IS_ADDR_V4MAPPED(&addr->Ipv6.sin6_addr)) {
      uint8_t* ip = &addr->Ipv6.sin6_addr.s6_addr[12];
      snprintf(buf, buf_len, "%u.%u.%u.%u:%u",
               ip[0], ip[1], ip[2], ip[3], (unsigned)ntohs(addr->Ipv6.sin6_port));
    } else {
      char ip[INET6_ADDRSTRLEN];
      if (inet_ntop(AF_INET6, addr->Ipv6.sin6_addr.s6_addr, ip, sizeof(ip)) != NULL) {
        snprintf(buf, buf_len, "[%s]:%u", ip, (unsigned)ntohs(addr->Ipv6.sin6_port));
      } else {
        snprintf(buf, buf_len, "[ipv6-unparseable]:%u",
                 (unsigned)ntohs(addr->Ipv6.sin6_port));
      }
    }
  } else {
    snprintf(buf, buf_len, "<unknown-family>:%u", (unsigned)ntohs(addr->Ipv6.sin6_port));
  }
}

// --- Handle ADDR_REQUEST from a client ---

static void _relay_handle_addr_request(
    relay_server_t* server, relay_client_entry_t* client,
    HQUIC connection, uint64_t message_id) {
  QUIC_ADDR remote_addr;
  uint32_t remote_addr_len = sizeof(remote_addr);
  QUIC_STATUS status = server->msquic->GetParam(
      connection, QUIC_PARAM_CONN_REMOTE_ADDRESS,
      &remote_addr_len, &remote_addr);
  if (QUIC_FAILED(status)) {
    log_error("relay: GetParam(CONN_REMOTE_ADDRESS) failed: 0x%x", status);
    return;
  }

  uint32_t reflexive_addr = 0;
  uint16_t reflexive_port = 0;
  wire_addr_t reflexive6;
  wire_addr_clear(&reflexive6);
  QUIC_ADDRESS_FAMILY family = QuicAddrGetFamily(&remote_addr);
  if (family == QUIC_ADDRESS_FAMILY_INET) {
    reflexive_addr = ntohl(remote_addr.Ipv4.sin_addr.s_addr);
    reflexive_port = ntohs(remote_addr.Ipv4.sin_port);
  } else if (family == QUIC_ADDRESS_FAMILY_INET6) {
    reflexive_port = ntohs(remote_addr.Ipv6.sin6_port);
    /* A v4-mapped peer address reports as v4. */
    if (IN6_IS_ADDR_V4MAPPED(&remote_addr.Ipv6.sin6_addr)) {
      reflexive_addr = (uint32_t)remote_addr.Ipv6.sin6_addr.s6_addr[12] << 24 |
                       ((uint32_t)remote_addr.Ipv6.sin6_addr.s6_addr[13] << 16) |
                       ((uint32_t)remote_addr.Ipv6.sin6_addr.s6_addr[14] << 8) |
                       (uint32_t)remote_addr.Ipv6.sin6_addr.s6_addr[15];
    } else {
      wire_addr_set_v6(&reflexive6, remote_addr.Ipv6.sin6_addr.s6_addr);
    }
  }

  wire_addr_response_t response;
  memset(&response, 0, sizeof(response));
  response.message_id = message_id;
  response.endpoint_id = client->endpoint_id;
  response.reflexive_addr = reflexive_addr;
  response.reflexive_port = reflexive_port;
  if (reflexive6.family != WIRE_ADDR_FAMILY_NONE) {
    response.reflexive6 = reflexive6;
  }

  cbor_item_t* cbor = wire_addr_response_encode(&response);
  if (cbor == NULL) {
    log_error("relay: failed to encode ADDR_RESPONSE CBOR");
    return;
  }

  size_t cbor_len = 0;
  unsigned char* cbor_data = NULL;
  cbor_serialize_alloc(cbor, &cbor_data, &cbor_len);
  cbor_decref(&cbor);

  if (cbor_data == NULL) {
    log_error("relay: failed to serialize ADDR_RESPONSE CBOR");
    return;
  }

  QUIC_STATUS send_status = _relay_send_on_stream(
      server, (HQUIC)client->stream, cbor_data, cbor_len);
  if (QUIC_FAILED(send_status)) {
    log_error("relay: failed to send ADDR_RESPONSE on stream");
  }
  free(cbor_data);
}

// --- Handle RELAY_SEND from a client ---

static void _relay_handle_relay_send(
    relay_server_t* server, relay_client_entry_t* src_client,
    wire_relay_send_t* relay_send) {
  (void)src_client;
  platform_mutex_lock(server->clients_lock);
  relay_client_entry_t* dest_client = _relay_find_client_by_endpoint(
      server, relay_send->dest_endpoint_id);
  if (dest_client == NULL) {
    platform_mutex_unlock(server->clients_lock);
    log_error("relay: dest endpoint %u not found", relay_send->dest_endpoint_id);
    return;
  }

  wire_relay_received_t received;
  memset(&received, 0, sizeof(received));
  received.src_endpoint_id = relay_send->src_endpoint_id;
  received.payload = relay_send->payload;
  received.payload_len = relay_send->payload_len;

  cbor_item_t* cbor = wire_relay_received_encode(&received);
  if (cbor == NULL) {
    platform_mutex_unlock(server->clients_lock);
    log_error("relay: failed to encode RELAY_RECEIVED CBOR");
    return;
  }

  size_t cbor_len = 0;
  unsigned char* cbor_data = NULL;
  cbor_serialize_alloc(cbor, &cbor_data, &cbor_len);
  cbor_decref(&cbor);

  if (cbor_data == NULL) {
    platform_mutex_unlock(server->clients_lock);
    log_error("relay: failed to serialize RELAY_RECEIVED CBOR");
    return;
  }

  QUIC_STATUS status = _relay_send_on_stream(
      server, (HQUIC)dest_client->stream, cbor_data, cbor_len);
  if (QUIC_FAILED(status)) {
    log_error("relay: failed to send RELAY_RECEIVED to endpoint %u",
              dest_client->endpoint_id);
  } else {
    log_info("relay: forwarded payload (%u B) from endpoint %u to %u",
             relay_send->payload_len, relay_send->src_endpoint_id,
             dest_client->endpoint_id);
  }
  platform_mutex_unlock(server->clients_lock);
  free(cbor_data);
}

// --- Process a complete framed message from a client ---

static void _relay_process_message(
    relay_server_t* server, relay_client_entry_t* client,
    HQUIC connection, uint8_t* msg_data, size_t msg_len) {
  struct cbor_load_result load_result;
  cbor_item_t* cbor = cbor_load(msg_data, msg_len, &load_result);
  if (cbor == NULL) {
    log_error("relay: failed to parse CBOR message from endpoint %u",
              client->endpoint_id);
    return;
  }

  uint8_t msg_type = wire_get_type(cbor);
  switch (msg_type) {
    case WIRE_ADDR_REQUEST: {
      wire_addr_request_t request;
      memset(&request, 0, sizeof(request));
      if (wire_addr_request_decode(cbor, &request) == 0) {
        _relay_handle_addr_request(server, client, connection, request.message_id);
      } else {
        log_error("relay: failed to decode ADDR_REQUEST from endpoint %u",
                  client->endpoint_id);
      }
      break;
    }
    case WIRE_RELAY_SEND: {
      wire_relay_send_t relay_send;
      memset(&relay_send, 0, sizeof(relay_send));
      if (wire_relay_send_decode(cbor, &relay_send) == 0) {
        relay_send.src_endpoint_id = client->endpoint_id;
        _relay_handle_relay_send(server, client, &relay_send);
        free(relay_send.payload);
      } else {
        log_error("relay: failed to decode RELAY_SEND from endpoint %u",
                  client->endpoint_id);
      }
      break;
    }
    case WIRE_RELAY_REBIND: {
      /* A client just re-registered (was forced off its old endpoint id).
         Broadcast the move to every OTHER active client so their cached
         per-peer dest ids self-heal ("dest endpoint X not found" storms).
         The originator already knows its new id — skip it. */
      wire_relay_rebind_t rebind;
      memset(&rebind, 0, sizeof(rebind));
      if (wire_relay_rebind_decode(cbor, &rebind) == 0) {
        if (rebind.old_endpoint_id != 0 && rebind.new_endpoint_id != 0) {
          /* Remember the move for later clients (registered after the
             broadcast missed them) — deduped by old id, bounded. */
          platform_mutex_lock(server->clients_lock);
          size_t rebind_slot = server->rebind_count;
          for (size_t idx = 0; idx < server->rebind_count; idx++) {
            if (server->rebinds[idx].old_endpoint_id ==
                rebind.old_endpoint_id) {
              rebind_slot = idx;
              break;
            }
          }
          if (rebind_slot == server->rebind_count &&
              rebind_slot < RELAY_MAX_REBINDS) {
            server->rebind_count++;
          }
          if (rebind_slot < RELAY_MAX_REBINDS) {
            server->rebinds[rebind_slot].old_endpoint_id =
                rebind.old_endpoint_id;
            server->rebinds[rebind_slot].new_endpoint_id =
                rebind.new_endpoint_id;
          }
          platform_mutex_unlock(server->clients_lock);
        }
        cbor_item_t* rebind_cbor = wire_relay_rebind_encode(&rebind);
        if (rebind_cbor != NULL) {
          unsigned char* rebind_data = NULL;
          size_t rebind_len = 0;
          cbor_serialize_alloc(rebind_cbor, &rebind_data, &rebind_len);
          cbor_decref(&rebind_cbor);
          if (rebind_data != NULL) {
            platform_mutex_lock(server->clients_lock);
            for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
              relay_client_entry_t* entry = &server->clients[index];
              if (!entry->active || entry->endpoint_id == client->endpoint_id) {
                continue;
              }
              QUIC_STATUS rebind_status = _relay_send_on_stream(
                  server, (HQUIC)entry->stream, rebind_data, rebind_len);
              if (QUIC_FAILED(rebind_status)) {
                log_error("relay: failed to send RELAY_REBIND to endpoint %u",
                          entry->endpoint_id);
              }
            }
            platform_mutex_unlock(server->clients_lock);
            log_info("relay: rebinding endpoint %u -> %u published by endpoint %u",
                     rebind.old_endpoint_id, rebind.new_endpoint_id,
                     client->endpoint_id);
            free(rebind_data);
          } else {
            log_error("relay: failed to serialize RELAY_REBIND CBOR");
          }
        } else {
          log_error("relay: failed to encode RELAY_REBIND CBOR");
        }
      } else {
        log_error("relay: failed to decode RELAY_REBIND from endpoint %u",
                  client->endpoint_id);
      }
      break;
    }
    default:
      log_error("relay: unknown message type %u from endpoint %u",
                msg_type, client->endpoint_id);
      break;
  }
  cbor_decref(&cbor);
}

// --- QUIC stream callback ---

static QUIC_STATUS QUIC_API _relay_stream_callback(
    HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
  (void)stream;
  relay_stream_context_t* ctx = (relay_stream_context_t*)context;
  relay_server_t* server = ctx->server;
  relay_client_entry_t* client = ctx->client;

  switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
      for (uint32_t index = 0; index < event->RECEIVE.BufferCount; index++) {
        const QUIC_BUFFER* buffer = &event->RECEIVE.Buffers[index];
        if (client->framer != NULL) {
          stream_framer_feed(client->framer, buffer->Buffer, buffer->Length);
        }
      }

      size_t msg_len = 0;
      uint8_t* msg_data = NULL;
      while ((msg_data = stream_framer_next(client->framer, &msg_len)) != NULL) {
        _relay_process_message(server, client, (HQUIC)client->connection, msg_data, msg_len);
        free(msg_data);
      }
      break;
    }
    case QUIC_STREAM_EVENT_SEND_COMPLETE: {
      relay_send_context_t* send_ctx = (relay_send_context_t*)event->SEND_COMPLETE.ClientContext;
      _relay_send_complete(send_ctx);
      break;
    }
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
      free(ctx);
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// --- QUIC connection callback ---

static QUIC_STATUS QUIC_API _relay_connection_callback(
    HQUIC connection, void* context, QUIC_CONNECTION_EVENT* event) {
  relay_server_t* server = (relay_server_t*)context;

  switch (event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
      platform_mutex_lock(server->clients_lock);
      if (server->num_clients >= RELAY_MAX_CLIENTS) {
        platform_mutex_unlock(server->clients_lock);
        log_error("relay: max clients reached, rejecting connection");
        server->msquic->ConnectionClose(connection);
        return QUIC_STATUS_SUCCESS;
      }

      // Find a free slot in the clients array
      size_t slot = server->num_clients;
      for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
        if (!server->clients[index].active) {
          slot = index;
          break;
        }
      }

      uint32_t endpoint_id = server->next_endpoint_id++;

      relay_client_entry_t* client = &server->clients[slot];
      client->endpoint_id = endpoint_id;
      client->connection = (void*)connection;
      client->active = 1;
      client->stream = NULL;
      client->framer = stream_framer_create();
      if (client->framer == NULL) {
        platform_mutex_unlock(server->clients_lock);
        log_error("relay: failed to create stream framer");
        client->active = 0;
        client->connection = NULL;
        server->msquic->ConnectionClose(connection);
        return QUIC_STATUS_SUCCESS;
      }

      server->num_clients++;
      /* Log the peer's remote address as seen by the QUIC stack. If this is a
         private/RFC1918 IP, the deployment is SNATing inbound traffic (e.g.
         Azure ACI does this), which breaks NAT hole-punching because the
         reflexive address advertised back to the client is unroutable. A
         VM with a public IP attached to the NIC sees the real client IP. */
      QUIC_ADDR peer_addr;
      uint32_t peer_addr_len = sizeof(peer_addr);
      if (QUIC_SUCCEEDED(server->msquic->GetParam(
              connection, QUIC_PARAM_CONN_REMOTE_ADDRESS,
              &peer_addr_len, &peer_addr))) {
        char peer_str[80];
        _format_quic_addr(&peer_addr, peer_str, sizeof(peer_str));
        log_info("relay: client connected with endpoint_id=%u, peer=%s, stream pending",
                 endpoint_id, peer_str);
      } else {
        log_info("relay: client connected with endpoint_id=%u, stream pending", endpoint_id);
      }
      platform_mutex_unlock(server->clients_lock);
      break;
    }
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
      // The client opens a bidirectional stream — accept it and set our callback
      platform_mutex_lock(server->clients_lock);
      relay_client_entry_t* client = NULL;
      for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
        if (server->clients[index].active &&
            server->clients[index].connection == (void*)connection) {
          client = &server->clients[index];
          break;
        }
      }
      if (client == NULL) {
        platform_mutex_unlock(server->clients_lock);
        log_error("relay: PEER_STREAM_STARTED for unknown connection");
        return QUIC_STATUS_SUCCESS;
      }

      if (client->stream != NULL) {
        platform_mutex_unlock(server->clients_lock);
        log_error("relay: client already has a stream, rejecting extra stream");
        return QUIC_STATUS_ABORTED;
      }

      relay_stream_context_t* stream_ctx = get_clear_memory(sizeof(relay_stream_context_t));
      if (stream_ctx == NULL) {
        platform_mutex_unlock(server->clients_lock);
        log_error("relay: failed to allocate stream context");
        return QUIC_STATUS_ABORTED;
      }

      stream_ctx->server = server;
      stream_ctx->client = client;

      HQUIC peer_stream = event->PEER_STREAM_STARTED.Stream;
      server->msquic->SetCallbackHandler(
          peer_stream, (void*)_relay_stream_callback, stream_ctx);
      client->stream = (void*)peer_stream;

      /* Replay any rebinds that happened while this client was disconnected
         or not yet connected (endpoint id moves broadcast to nobody). A
         fresh client caches other peers' ids from before ITS lifetime —
         without the replay, its stale dest ids would drop at this relay
         forever. Endpoint ids are unique per relay session, so a remembered
         {old -> new} entry is always valid while the session lives. */
      if (server->rebind_count > 0) {
        for (size_t rebind_index = 0; rebind_index < server->rebind_count;
             rebind_index++) {
          wire_relay_rebind_t replay;
          memset(&replay, 0, sizeof(replay));
          replay.old_endpoint_id = server->rebinds[rebind_index].old_endpoint_id;
          replay.new_endpoint_id = server->rebinds[rebind_index].new_endpoint_id;
          cbor_item_t* replay_cbor = wire_relay_rebind_encode(&replay);
          if (replay_cbor == NULL) {
            continue;
          }
          unsigned char* replay_data = NULL;
          size_t replay_len = 0;
          cbor_serialize_alloc(replay_cbor, &replay_data, &replay_len);
          cbor_decref(&replay_cbor);
          if (replay_data == NULL) {
            continue;
          }
          QUIC_STATUS replay_status = _relay_send_on_stream(
              server, (HQUIC)client->stream, replay_data, replay_len);
          (void)replay_status;
          log_info("relay: replaying rebind %u -> %u to endpoint %u",
                   replay.old_endpoint_id, replay.new_endpoint_id,
                   client->endpoint_id);
          free(replay_data);
        }
      }

      log_info("relay: client endpoint_id=%u stream started", client->endpoint_id);
      platform_mutex_unlock(server->clients_lock);
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
      log_error("relay: connection %p shutdown by transport, status=0x%x, error_code=0x%lx",
               (void*)connection,
               event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status,
               (unsigned long)event->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
      log_error("relay: connection %p shutdown by peer, error_code=0x%lx",
               (void*)connection,
               (unsigned long)event->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
      platform_mutex_lock(server->clients_lock);
      for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
        if (server->clients[index].active &&
            server->clients[index].connection == (void*)connection) {
          uint32_t endpoint_id = server->clients[index].endpoint_id;
          if (server->clients[index].stream != NULL) {
            server->msquic->StreamClose((HQUIC)server->clients[index].stream);
          }
          _relay_remove_client(server, &server->clients[index]);
          if (server->num_clients > 0) {
            server->num_clients--;
          }
          log_info("relay: client endpoint_id=%u disconnected", endpoint_id);
          break;
        }
      }
      platform_mutex_unlock(server->clients_lock);
      server->msquic->ConnectionClose(connection);
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// --- QUIC listener callback ---

static QUIC_STATUS QUIC_API _relay_listener_callback(
    HQUIC listener_handle, void* context, QUIC_LISTENER_EVENT* event) {
  (void)listener_handle;
  relay_server_t* server = (relay_server_t*)context;

  switch (event->Type) {
    case QUIC_LISTENER_EVENT_NEW_CONNECTION: {
      HQUIC connection = event->NEW_CONNECTION.Connection;
      server->msquic->SetCallbackHandler(
          connection,
          (void*)_relay_connection_callback,
          server);
      server->msquic->ConnectionSetConfiguration(
          connection,
          server->configuration);
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// --- I/O thread ---

static void* _relay_server_thread(void* arg) {
  relay_server_t* server = (relay_server_t*)arg;
  platform_thread_setup_stack();
  while (ATOMIC_LOAD(&server->running)) {
    _destroy_stack_drain(server);
    pd_loop_run_once(server->loop, 100);
  }
  return NULL;
}

// --- Public API ---

relay_server_t* relay_server_create(scheduler_pool_t* pool) {
  relay_server_t* server = get_clear_memory(sizeof(relay_server_t));
  if (server == NULL) return NULL;

  server->pool = pool;
  server->running = ATOMIC_VAR_INIT(0);
  server->next_endpoint_id = 1;

  actor_init(&server->actor, server, relay_server_dispatch, pool);

  server->clients_lock = platform_mutex_create();
  _destroy_stack_init(server);

  server->loop = pd_loop_create(NULL);
  if (server->loop == NULL) {
    platform_mutex_destroy(server->clients_lock);
    _destroy_stack_destroy(server);
    actor_destroy(&server->actor);
    free(server);
    return NULL;
  }

  server->msquic = offs_msquic_open();
  if (server->msquic == NULL) {
    pd_loop_destroy(server->loop);
    platform_mutex_destroy(server->clients_lock);
    _destroy_stack_destroy(server);
    actor_destroy(&server->actor);
    free(server);
    return NULL;
  }

  return server;
}

void relay_server_destroy(relay_server_t* server) {
  if (server == NULL) return;

  if (ATOMIC_LOAD(&server->running)) {
    relay_server_stop(server);
  }

  /* Take clients_lock defensively during the residual cleanup. After
     relay_server_stop awaited quiesce, all SHUTDOWN_COMPLETE handlers
     should have run, so clients[index].active == 0 for all entries and
     this loop is a no-op. The lock guards against a late callback that
     raced the quiesce poll. See concurrency-pass.md F6. */
  platform_mutex_lock(server->clients_lock);
  for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
    if (server->clients[index].active) {
      if (server->clients[index].stream != NULL && server->msquic != NULL) {
        server->msquic->StreamClose((HQUIC)server->clients[index].stream);
      }
      _relay_remove_client(server, &server->clients[index]);
    }
  }
  platform_mutex_unlock(server->clients_lock);

  if (server->listener != NULL) {
    server->msquic->ListenerClose(server->listener);
  }
  if (server->configuration != NULL) {
    server->msquic->ConfigurationClose(server->configuration);
  }
  if (server->registration != NULL) {
    server->msquic->RegistrationClose(server->registration);
  }
  offs_msquic_close();
  if (server->loop != NULL) {
    pd_loop_destroy(server->loop);
  }
  if (server->cert_path != NULL) { free(server->cert_path); server->cert_path = NULL; }
  if (server->key_path != NULL) { free(server->key_path); server->key_path = NULL; }
  if (server->peer_verify != NULL) {
    peer_verify_ctx_destroy((peer_verify_ctx_t*)server->peer_verify);
    server->peer_verify = NULL;
  }
  _destroy_stack_destroy(server);
  platform_mutex_destroy(server->clients_lock);
  actor_destroy(&server->actor);
  free(server);
}

int relay_server_start(relay_server_t* server, const char* host, uint16_t port) {
  if (server == NULL) return -1;

  QUIC_STATUS status;

  QUIC_REGISTRATION_CONFIG reg_config = {
    "offs_relay",
    QUIC_EXECUTION_PROFILE_LOW_LATENCY
  };
  if (QUIC_FAILED(status = server->msquic->RegistrationOpen(
          &reg_config, &server->registration))) {
    log_error("relay: RegistrationOpen failed: 0x%x", status);
    return -1;
  }

  QUIC_BUFFER alpn = { sizeof("offs_relay") - 1, (uint8_t*)"offs_relay" };

  QUIC_SETTINGS settings = {0};
  settings.PeerBidiStreamCount = 1;
  settings.IsSet.PeerBidiStreamCount = TRUE;
  settings.IdleTimeoutMs = 120000;
  settings.IsSet.IdleTimeoutMs = TRUE;
  settings.KeepAliveIntervalMs = 15000;
  settings.IsSet.KeepAliveIntervalMs = TRUE;
  /* disconnect timeout: msquic's 16s DEFAULT kills any connection with one
     unacked ack-eliciting packet (keepalive PINGs!) outstanding past it —
     the spurious 0x6e CONNECTION_TIMEOUT deaths. Give loss detection room:
     keepalive PINGs at 15s must survive a burst of packet loss. OFFS-277. */
  settings.DisconnectTimeoutMs = 120000;
  settings.IsSet.DisconnectTimeoutMs = TRUE;

  if (QUIC_FAILED(status = server->msquic->ConfigurationOpen(
          server->registration,
          &alpn,
          1,
          &settings,
          sizeof(settings),
          NULL,
          &server->configuration))) {
    log_error("relay: ConfigurationOpen failed: 0x%x", status);
    server->msquic->RegistrationClose(server->registration);
    server->registration = NULL;
    return -1;
  }

  QUIC_CREDENTIAL_CONFIG cred_config = {0};
  QUIC_CERTIFICATE_FILE cert_file = {0};
  if (server->cert_path && server->key_path) {
    cert_file.CertificateFile = server->cert_path;
    cert_file.PrivateKeyFile = server->key_path;
    cred_config.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    cred_config.CertificateFile = &cert_file;
    if (server->peer_verify != NULL) {
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE;
      cred_config.CaCertificateFile = peer_verify_ctx_path(
          (peer_verify_ctx_t*)server->peer_verify);
    } else if (server->allow_secure) {
      log_error("relay_server: allow_secure=true but no CA configured — "
                "refusing to start. Provide a CA certificate or set "
                "allow_secure=false.");
      server->msquic->ConfigurationClose(server->configuration);
      server->configuration = NULL;
      server->msquic->RegistrationClose(server->registration);
      server->registration = NULL;
      return -1;
    } else {
      log_info("relay_server: running without CA-based peer validation "
               "(allow_secure=false). Set allow_secure=true and configure a CA "
               "to require validated peer certificates.");
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
  } else {
    if (server->peer_verify != NULL) {
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE;
      cred_config.CaCertificateFile = peer_verify_ctx_path(
          (peer_verify_ctx_t*)server->peer_verify);
    } else if (server->allow_secure) {
      log_error("relay_server: allow_secure=true but no CA configured — "
                "refusing to start. Provide a CA certificate or set "
                "allow_secure=false.");
      server->msquic->ConfigurationClose(server->configuration);
      server->configuration = NULL;
      server->msquic->RegistrationClose(server->registration);
      server->registration = NULL;
      return -1;
    } else {
      log_info("relay_server: running without CA-based peer validation "
               "(allow_secure=false). Set allow_secure=true and configure a CA "
               "to require validated peer certificates.");
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
  }

  if (QUIC_FAILED(status = server->msquic->ConfigurationLoadCredential(
          server->configuration,
          &cred_config))) {
    log_error("relay: ConfigurationLoadCredential failed: 0x%x", status);
    server->msquic->ConfigurationClose(server->configuration);
    server->configuration = NULL;
    server->msquic->RegistrationClose(server->registration);
    server->registration = NULL;
    return -1;
  }

  if (QUIC_FAILED(status = server->msquic->ListenerOpen(
          server->registration,
          _relay_listener_callback,
          server,
          &server->listener))) {
    log_error("relay: ListenerOpen failed: 0x%x", status);
    server->msquic->ConfigurationClose(server->configuration);
    server->configuration = NULL;
    server->msquic->RegistrationClose(server->registration);
    server->registration = NULL;
    return -1;
  }

  QUIC_ADDR addr;
  QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
  if (host != NULL) {
    QuicAddrFromString(host, port, &addr);
  } else {
    QuicAddrSetPort(&addr, port);
  }

  if (QUIC_FAILED(status = server->msquic->ListenerStart(
          server->listener,
          &alpn,
          1,
          &addr))) {
    log_error("relay: ListenerStart failed: 0x%x", status);
    server->msquic->ListenerClose(server->listener);
    server->listener = NULL;
    server->msquic->ConfigurationClose(server->configuration);
    server->configuration = NULL;
    server->msquic->RegistrationClose(server->registration);
    server->registration = NULL;
    return -1;
  }

  server->listen_port = port;

  ATOMIC_STORE(&server->running, 1);
  server->thread = platform_thread_create(_relay_server_thread, server);
  if (server->thread == NULL) {
    ATOMIC_STORE(&server->running, 0);
    log_error("relay: platform_thread_create failed");
    return -1;
  }

  log_info("relay: listening on port %u", port);
  return 0;
}

void relay_server_stop(relay_server_t* server) {
  if (server == NULL) return;
  ATOMIC_STORE(&server->running, 0);
  pd_loop_async_send(server->loop, NULL);
  platform_thread_join(server->thread);
  if (server->listener != NULL) {
    server->msquic->ListenerStop(server->listener);
  }

  /* Shut down all client connections and await SHUTDOWN_COMPLETE quiesce
     before relay_server_destroy frees the client table. Without this,
     MsQuic callbacks (_relay_stream_callback RECEIVE reading client->framer
     via stream_framer_feed, and _relay_connection_callback SHUTDOWN_COMPLETE
     calling StreamClose + _relay_remove_client) still fire on MsQuic threads
     during destroy and touch freed state, or double StreamClose (destroy's
     loop vs the callback's SHUTDOWN_COMPLETE handler). See concurrency-pass.md
     F6. */
  platform_mutex_lock(server->clients_lock);
  for (size_t index = 0; index < RELAY_MAX_CLIENTS; index++) {
    if (server->clients[index].active &&
        server->clients[index].connection != NULL) {
      server->msquic->ConnectionShutdown(
          (HQUIC)server->clients[index].connection,
          QUIC_CONNECTION_SHUTDOWN_FLAG_NONE,
          0);
    }
  }
  size_t remaining = server->num_clients;
  platform_mutex_unlock(server->clients_lock);

  /* Await quiesce: poll num_clients until 0 or a 5s timeout. The
     _relay_connection_callback SHUTDOWN_COMPLETE handler decrements
     num_clients and calls _relay_remove_client + ConnectionClose under
     clients_lock. Do NOT null clients[index].connection here — the
     SHUTDOWN_COMPLETE handler matches its connection handle against
     clients[index].connection and will null it via _relay_remove_client. */
  for (int wait_ms = 0; wait_ms < 5000 && remaining > 0; wait_ms += 10) {
    platform_sleep_ms(10);
    platform_mutex_lock(server->clients_lock);
    remaining = server->num_clients;
    platform_mutex_unlock(server->clients_lock);
  }
  if (remaining > 0) {
    log_error("relay: shutdown timed out with %zu clients still active",
              remaining);
  }
}

void relay_server_dispatch(void* state, message_t* msg) {
  relay_server_t* server = (relay_server_t*)state;
  if (msg == NULL) return;
  (void)server;
}

#else // !HAS_MSQUIC — stub implementations

#include <stdlib.h>

relay_server_t* relay_server_create(scheduler_pool_t* pool) {
  (void)pool;
  return NULL;
}

void relay_server_destroy(relay_server_t* server) {
  (void)server;
}

int relay_server_start(relay_server_t* server, const char* host, uint16_t port) {
  (void)server;
  (void)host;
  (void)port;
  return -1;
}

void relay_server_stop(relay_server_t* server) {
  (void)server;
}

void relay_server_dispatch(void* state, message_t* msg) {
  (void)state;
  (void)msg;
}

#endif // HAS_MSQUIC