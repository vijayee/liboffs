//
// Created by victor on 5/16/26.
//

#include "relay_client.h"
#include "msquic_singleton.h"
#include "wire.h"
#include "nat_detect.h"
#include "../Util/allocator.h"
#include "../Util/log.h"
#include <cbor.h>
#include "peer_verify.h"

#ifdef HAS_MSQUIC

#include <msquic.h>
#include <string.h>
#include <poll-dancer/poll-dancer.h>
#ifdef _WIN32
#include <winsock2.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/x509.h>
#else
#include <arpa/inet.h>
#include <unistd.h>
#endif

// --- Send context: wraps framed data for QUIC StreamSend completion ---

typedef struct relay_send_context_t {
  QUIC_BUFFER buffer;
  uint8_t* framed_data;
} relay_send_context_t;

static void _relay_send_complete(void* context) {
  relay_send_context_t* send_context = (relay_send_context_t*)context;
  if (send_context != NULL) {
    free(send_context->framed_data);
    free(send_context);
  }
}

// --- Destroy stack for deferred pd_watcher cleanup ---

static void _destroy_stack_init(relay_client_t* client) {
  client->destroy_lock = platform_mutex_create();
  client->destroy_head = NULL;
}

static void PLATFORM_UNUSED _destroy_stack_push(relay_client_t* client, pd_watcher_t* watcher) {
  relay_client_destroy_node_t* node = get_clear_memory(sizeof(relay_client_destroy_node_t));
  if (node == NULL) {
    log_error("relay_client: failed to allocate destroy stack node");
    pd_watcher_destroy(watcher);
    return;
  }
  node->watcher = watcher;
  platform_mutex_lock(client->destroy_lock);
  node->next = client->destroy_head;
  client->destroy_head = node;
  platform_mutex_unlock(client->destroy_lock);
  pd_loop_async_send(client->loop, NULL);
}

static void _destroy_stack_drain(relay_client_t* client) {
  relay_client_destroy_node_t* node;
  platform_mutex_lock(client->destroy_lock);
  node = client->destroy_head;
  client->destroy_head = NULL;
  platform_mutex_unlock(client->destroy_lock);
  while (node != NULL) {
    relay_client_destroy_node_t* next = node->next;
    if (node->stream != NULL && client->msquic != NULL) {
      client->msquic->StreamClose((HQUIC)node->stream);
    } else {
      pd_watcher_destroy(node->watcher);
    }
    free(node);
    node = next;
  }
}

static void _destroy_stack_destroy(relay_client_t* client) {
  _destroy_stack_drain(client);
  platform_mutex_destroy(client->destroy_lock);
}

/* OFFS-254 pattern: StreamClose must not run from an arbitrary actor thread
 * — defer it to the loop thread, where the drain runs. */
static void _destroy_stack_push_stream(relay_client_t* client, void* stream) {
  relay_client_destroy_node_t* node = get_clear_memory(sizeof(relay_client_destroy_node_t));
  if (node == NULL) {
    log_error("relay_client: failed to allocate destroy stack node");
    if (client->msquic != NULL) {
      client->msquic->StreamClose((HQUIC)stream);
    }
    return;
  }
  node->watcher = NULL;
  node->stream = stream;
  platform_mutex_lock(client->destroy_lock);
  node->next = client->destroy_head;
  client->destroy_head = node;
  platform_mutex_unlock(client->destroy_lock);
  pd_loop_async_send(client->loop, NULL);
}

// --- Send helper: frame CBOR data and StreamSend ---

static QUIC_STATUS _relay_client_send_on_stream(
    relay_client_t* client, const uint8_t* data, size_t data_len) {
  size_t framed_len = 0;
  uint8_t* framed = stream_frame_encode(data, data_len, &framed_len);
  if (framed == NULL) {
    log_error("relay_client: failed to frame message for stream send");
    return QUIC_STATUS_OUT_OF_MEMORY;
  }

  relay_send_context_t* send_context = get_clear_memory(sizeof(relay_send_context_t));
  if (send_context == NULL) {
    free(framed);
    return QUIC_STATUS_OUT_OF_MEMORY;
  }
  send_context->framed_data = framed;
  send_context->buffer.Buffer = framed;
  send_context->buffer.Length = (uint32_t)framed_len;

  QUIC_STATUS status = client->msquic->StreamSend(
      client->stream, &send_context->buffer, 1, QUIC_SEND_FLAG_NONE, send_context);
  if (QUIC_FAILED(status)) {
    log_error("relay_client: StreamSend failed: 0x%x", status);
    free(framed);
    free(send_context);
  }
  return status;
}

// --- Process a complete framed message from the relay server ---

static void _relay_client_process_message(
    relay_client_t* client, uint8_t* msg_data, size_t msg_len) {
  struct cbor_load_result load_result;
  cbor_item_t* cbor = cbor_load(msg_data, msg_len, &load_result);
  if (cbor == NULL) {
    log_error("relay_client: failed to parse CBOR message");
    return;
  }

  uint8_t msg_type = wire_get_type(cbor);
  switch (msg_type) {
    case WIRE_ADDR_RESPONSE: {
      wire_addr_response_t response;
      memset(&response, 0, sizeof(response));
      if (wire_addr_response_decode(cbor, &response) == 0) {
        /* The struct persists across reconnects: local_endpoint_id still
           holds the PREVIOUS registration's id when the relay handed us a
           fresh one. Publish the move so every peer still caching the old
           id rebinds (the 'dest endpoint X not found' storm heals). */
        uint32_t previous_endpoint_id = client->local_endpoint_id;
        client->local_endpoint_id = response.endpoint_id;
        client->reflexive_addr = response.reflexive_addr;
        client->reflexive_port = response.reflexive_port;
        /* Decoder always fills the field: v4 fallback for old-format
           senders, so the family is V4 or V6 after decode. */
        client->reflexive6 = response.reflexive6;
        log_info("relay_client: received ADDR_RESPONSE, endpoint_id=%u, addr=%u:%u, v6_family=%u",
                 response.endpoint_id, response.reflexive_addr, response.reflexive_port,
                 response.reflexive6.family);
        if (previous_endpoint_id != 0 &&
            previous_endpoint_id != response.endpoint_id) {
          wire_relay_rebind_t* rebind = get_clear_memory(sizeof(wire_relay_rebind_t));
          if (rebind != NULL) {
            rebind->old_endpoint_id = previous_endpoint_id;
            rebind->new_endpoint_id = response.endpoint_id;
            message_t rebind_msg;
            memset(&rebind_msg, 0, sizeof(rebind_msg));
            rebind_msg.type = RELAY_CLIENT_REBIND;
            rebind_msg.payload = rebind;
            rebind_msg.payload_destroy = (void (*)(void*))wire_relay_rebind_destroy;
            actor_send(&client->actor, &rebind_msg);
          } else {
            log_error("relay_client: failed to allocate REBIND payload");
          }
        }

        /* Forward the response to the NAT detection actor if active so it can
           compare reflexive addresses from two relays and classify the local
           NAT type. The payload carries source_client = client so nat_detect
           can match it against detect->relay_a / detect->relay_b. The relay
           client stays alive for the lifetime of nat_detect (nat_detect_destroy
           destroys relay_a/relay_b), so the pointer is valid. See audit #18. */
        if (client->network != NULL && client->network->nat_detect != NULL) {
          network_addr_response_payload_t* addr_payload =
              get_clear_memory(sizeof(network_addr_response_payload_t));
          if (addr_payload != NULL) {
            addr_payload->endpoint_id = response.endpoint_id;
            addr_payload->reflexive_addr = response.reflexive_addr;
            addr_payload->reflexive_port = response.reflexive_port;
            addr_payload->source_client = client;
            message_t addr_msg;
            memset(&addr_msg, 0, sizeof(addr_msg));
            addr_msg.type = NETWORK_ADDR_RESPONSE;
            addr_msg.payload = addr_payload;
            addr_msg.payload_destroy = free;
            actor_send(&client->network->nat_detect->actor, &addr_msg);
          }
        }
      } else {
        log_error("relay_client: failed to decode ADDR_RESPONSE");
      }
      break;
    }
    case WIRE_RELAY_RECEIVED: {
      wire_relay_received_t received;
      memset(&received, 0, sizeof(received));
      if (wire_relay_received_decode(cbor, &received) == 0) {
        log_info("relay_client: received relayed payload (%u B) from endpoint %u",
                 received.payload_len, received.src_endpoint_id);
        // Create payload and actor_send NETWORK_RELAY_RECEIVED to network
        wire_relay_received_t* payload = get_clear_memory(sizeof(wire_relay_received_t));
        if (payload != NULL) {
          payload->src_endpoint_id = received.src_endpoint_id;
          payload->payload = received.payload;
          payload->payload_len = received.payload_len;
          // Transfer ownership of payload data — do not free received.payload
          message_t msg;
          memset(&msg, 0, sizeof(msg));
          msg.type = NETWORK_RELAY_RECEIVED;
          msg.payload = payload;
          msg.payload_destroy = (void (*)(void*))wire_relay_received_destroy;
          actor_send(&client->network->actor, &msg);
        } else {
          free(received.payload);
          log_error("relay_client: failed to allocate RELAY_RECEIVED payload");
        }
      } else {
        log_error("relay_client: failed to decode RELAY_RECEIVED");
      }
      break;
    }
    case WIRE_RELAY_REBIND: {
      wire_relay_rebind_t rebind;
      memset(&rebind, 0, sizeof(rebind));
      if (wire_relay_rebind_decode(cbor, &rebind) == 0) {
        /* Another peer re-registered: heal our cached endpoint ids. */
        wire_relay_rebind_t* payload = get_clear_memory(sizeof(wire_relay_rebind_t));
        if (payload != NULL) {
          payload->old_endpoint_id = rebind.old_endpoint_id;
          payload->new_endpoint_id = rebind.new_endpoint_id;
          message_t msg;
          memset(&msg, 0, sizeof(msg));
          msg.type = NETWORK_RELAY_REBIND;
          msg.payload = payload;
          msg.payload_destroy = (void (*)(void*))wire_relay_rebind_destroy;
          actor_send(&client->network->actor, &msg);
        } else {
          log_error("relay_client: failed to allocate RELAY_REBIND payload");
        }
      } else {
        log_error("relay_client: failed to decode RELAY_REBIND");
      }
      break;
    }
    default:
      log_error("relay_client: unknown message type %u from relay server", msg_type);
      break;
  }
  cbor_decref(&cbor);
}

// --- QUIC stream callback ---

static QUIC_STATUS QUIC_API _relay_client_stream_callback(
    HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
  (void)stream;
  relay_client_t* client = (relay_client_t*)context;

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
        _relay_client_process_message(client, msg_data, msg_len);
        free(msg_data);
      }
      break;
    }
    case QUIC_STREAM_EVENT_SEND_COMPLETE: {
      relay_send_context_t* send_context =
          (relay_send_context_t*)event->SEND_COMPLETE.ClientContext;
      _relay_send_complete(send_context);
      break;
    }
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
      log_info("relay_client: stream shutdown complete");
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// --- QUIC connection callback ---

static QUIC_STATUS QUIC_API _relay_client_connection_callback(
    HQUIC connection, void* context, QUIC_CONNECTION_EVENT* event) {
  relay_client_t* client = (relay_client_t*)context;

  switch (event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
      log_info("relay_client: connected to relay server");
      client->retry_count = 0;  // reset retry counter on successful connection
      client->backoff_attempt = 0;  // and the long-haul backoff ladder

      // Open a bidirectional stream for relay communication
      HQUIC stream = NULL;
      QUIC_STATUS status = client->msquic->StreamOpen(
          connection, QUIC_STREAM_OPEN_FLAG_NONE,
          _relay_client_stream_callback, client, &stream);
      if (QUIC_FAILED(status)) {
        log_error("relay_client: StreamOpen failed: 0x%x", status);
        client->msquic->ConnectionClose(connection);
        client->connection = NULL;
        return QUIC_STATUS_SUCCESS;
      }

      client->stream = stream;

      status = client->msquic->StreamStart(stream, QUIC_STREAM_START_FLAG_NONE);
      if (QUIC_FAILED(status)) {
        log_error("relay_client: StreamStart failed: 0x%x", status);
        client->msquic->StreamClose(stream);
        client->stream = NULL;
        client->msquic->ConnectionClose(connection);
        client->connection = NULL;
        return QUIC_STATUS_SUCCESS;
      }

      ATOMIC_STORE(&client->connected, 1);

      // Send ADDR_REQUEST to learn our endpoint ID from the relay server.
      wire_addr_request_t* addr_req = get_clear_memory(sizeof(wire_addr_request_t));
      if (addr_req != NULL) {
        message_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.type = RELAY_CLIENT_ADDR_REQUEST;
        msg.payload = addr_req;
        msg.payload_destroy = free;
        actor_send(&client->actor, &msg);
      }
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
      QUIC_STATUS shutdown_status = event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
      log_error("relay_client: connection shutdown by transport, "
               "status=0x%x, error_code=0x%lx",
               shutdown_status,
               (unsigned long)event->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
      // Schedule a retry for ANY transport-initiated shutdown (not one we
      // requested ourselves). UNREACHABLE is transient (MsQuic returns it on
      // localhost when multiple QUIC connections start concurrently), but a
      // bounced relay server surfaces as a different status (e.g. 0x6e on
      // container restart) — without this, clients stayed orphaned until
      // process restart. The retry budget (max_retries at the base delay)
      // bounds the fast ladder for a relay that just came back; past it the
      // connection keeps retrying long-haul with exponential backoff up to
      // RELAY_BACKOFF_MAX_MS (see SHUTDOWN_COMPLETE below), reset on success.
      // App-initiated shutdowns (shutdown_pending) never retry.
      if (!client->shutdown_pending) {
        if (client->retry_count < client->max_retries) {
          client->retry_count++;
        }
        if (client->backoff_attempt < RELAY_BACKOFF_MAX_ATTEMPT) {
          client->backoff_attempt++;
        }
        log_info("relay_client: shutdown — scheduling retry attempt %u (budget %u/%u)",
                 client->backoff_attempt, client->retry_count, client->max_retries);
      }
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
      log_error("relay_client: connection shutdown by peer, "
               "error_code=0x%lx",
               (unsigned long)event->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
      // A relay restart surfaces as a graceful peer-initiated close (the
      // server never gets to send a transport error) — schedule the same
      // backoff-ladder retry as the transport-initiated path, or a bounced
      // relay orphans the client until process restart.
      if (!client->shutdown_pending) {
        if (client->retry_count < client->max_retries) {
          client->retry_count++;
        }
        if (client->backoff_attempt < RELAY_BACKOFF_MAX_ATTEMPT) {
          client->backoff_attempt++;
        }
        log_info("relay_client: peer shutdown — scheduling retry attempt %u (budget %u/%u)",
                 client->backoff_attempt, client->retry_count, client->max_retries);
      }
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
      log_info("relay_client: connection shutdown complete, "
               "handshake_completed=%u, peer_ack=%u, app_close_in_progress=%u",
               event->SHUTDOWN_COMPLETE.HandshakeCompleted,
               event->SHUTDOWN_COMPLETE.PeerAcknowledgedShutdown,
               event->SHUTDOWN_COMPLETE.AppCloseInProgress);
      /* Stale-guard: a superseded connection's completion (e.g. the one a
         forced reconnect tore down) must not touch the CURRENT connection's
         state — the forced teardown can outlive the re-dial. */
      if (connection != client->connection) {
        log_info("relay_client: stale shutdown complete (event=%p current=%p) ignored",
                 (void*)connection, (void*)client->connection);
        break;
      }
      ATOMIC_STORE(&client->connected, 0);

      // If a retry was scheduled, attempt reconnect. We defer the retry to
      // the I/O thread via actor_send to avoid blocking the MsQuic worker
      // thread and to prevent thread leaks from spawning a new I/O thread
      // while the old one is still running. The delay is the exponential
      // backoff: base << (attempt-1), doubling per consecutive failure up to
      // RELAY_BACKOFF_MAX_MS — never a permanent stop, so a relay that
      // returns is picked up again, but a dead one stops flooding the log.
      if (client->backoff_attempt > 0 &&
          !client->shutdown_pending && ATOMIC_LOAD(&client->running)) {

        // Clean up the current QUIC connection resources before retrying.
        // NOTE: the CONFIGURATION (and the registration it hangs off) is
        // deliberately KEPT: its credentials were loaded once at connect
        // (OFFS-277 — a SECOND ConfigurationLoadCredential of the same PEM
        // can fail with QUIC_STATUS_TLS_ERROR 0x7e at this vintage after a
        // transport death), and re-dialing only needs ConnectionStart on the
        // retained configuration. Destroy reclaims both.
        if (client->stream != NULL) {
          client->msquic->StreamClose(client->stream);
          client->stream = NULL;
        }
        client->msquic->ConnectionClose(client->connection);
        client->connection = NULL;
        if (client->framer != NULL) {
          stream_framer_destroy(client->framer);
          client->framer = NULL;
        }

        // Defer reconnect to the I/O thread — it will back off and call
        // relay_client_connect from a safe context. Long-haul attempts past
        // the budget keep doubling: base << (attempt-1), capped.
        uint32_t shift = client->backoff_attempt - 1;
        unsigned long delay_ms =
            (shift >= RELAY_BACKOFF_MAX_ATTEMPT)
                ? RELAY_BACKOFF_MAX_MS
                : (unsigned long)client->retry_delay_ms << shift;
        if (delay_ms > RELAY_BACKOFF_MAX_MS) {
          delay_ms = RELAY_BACKOFF_MAX_MS;
        }
        log_info("relay_client: scheduling retry (attempt %u, budget %u/%u) to %s:%u in %lums",
                 client->backoff_attempt, client->retry_count, client->max_retries,
                 client->relay_host ? client->relay_host : "127.0.0.1",
                 client->relay_port, delay_ms);

        relay_retry_payload_t* retry_payload = get_clear_memory(sizeof(relay_retry_payload_t));
        if (retry_payload != NULL) {
          retry_payload->delay_ms = delay_ms;
          message_t msg;
          memset(&msg, 0, sizeof(msg));
          msg.type = RELAY_CLIENT_RETRY;
          msg.payload = retry_payload;
          msg.payload_destroy = free;
          actor_send(&client->actor, &msg);
        }
      }
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// --- I/O thread ---

static void* _relay_client_thread(void* arg) {
  relay_client_t* client = (relay_client_t*)arg;
  platform_thread_setup_stack();
  while (ATOMIC_LOAD(&client->running)) {
    _destroy_stack_drain(client);
    pd_loop_run_once(client->loop, 100);
  }
  return NULL;
}

// --- Public API ---

relay_client_t* relay_client_create(network_t* network, scheduler_pool_t* pool,
                                    uint8_t max_retries, uint32_t retry_delay_ms) {
  relay_client_t* client = get_clear_memory(sizeof(relay_client_t));
  if (client == NULL) return NULL;

  client->network = network;
  client->pool = pool;
  client->max_retries = max_retries;
  client->retry_delay_ms = retry_delay_ms;

  // Create peer verifier if CA cert is loaded in authority
  if (network != NULL && network->authority != NULL &&
      network->authority->ca_cert_data != NULL && network->authority->ca_cert_len > 0) {
    client->peer_verify = peer_verify_ctx_create(
        network->authority->ca_cert_data, network->authority->ca_cert_len);
  }
  client->running = ATOMIC_VAR_INIT(0);

  actor_init(&client->actor, client, relay_client_dispatch, pool);

  _destroy_stack_init(client);

  client->loop = pd_loop_create(NULL);
  if (client->loop == NULL) {
    _destroy_stack_destroy(client);
    actor_destroy(&client->actor);
    free(client);
    return NULL;
  }

  client->msquic = offs_msquic_open();
  if (client->msquic == NULL) {
    pd_loop_destroy(client->loop);
    _destroy_stack_destroy(client);
    actor_destroy(&client->actor);
    free(client);
    return NULL;
  }

  return client;
}

#ifdef _WIN32
/* Schannel/QUIC cannot read PEM certificate files
 * (QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE fails with E_NOINTERFACE on Windows),
 * so this mirrors quic_listener's Windows credential path: build an in-memory
 * PKCS12 from the PEM files, import it via PFXImportCertStore with flags=0
 * (which persists the private key into a CNG container), and hand the
 * resulting PCCERT_CONTEXT to msquic. The store/context live on the client and
 * are released by _relay_unload_windows_credential AFTER ConfigurationClose,
 * since Schannel holds the context for the credential handle's lifetime. The
 * key container is best-effort deleted on unload so a clean daemon restart
 * leaves no residue. Returns 0 on success, -1 on failure. */
static int _relay_load_windows_credential(relay_client_t* client,
                                          QUIC_CREDENTIAL_CONFIG* cred_config) {
  if (client->win_cert_context != NULL) {
    /* Retry path: the configuration handle is still open, so Schannel still
     * holds the previously imported context — reuse it instead of importing
     * a second store that would leak the first. */
    cred_config->Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_CONTEXT;
    cred_config->CertificateContext =
        (QUIC_CERTIFICATE*)(ULONG_PTR)client->win_cert_context;
    return 0;
  }
  BIO* cert_bio = BIO_new_file(client->cert_path, "rb");
  if (cert_bio == NULL) {
    log_error("relay_client: cannot open cert file %s", client->cert_path);
    return -1;
  }
  X509* cert = PEM_read_bio_X509(cert_bio, NULL, NULL, NULL);
  BIO_free(cert_bio);
  if (cert == NULL) {
    log_error("relay_client: cannot parse PEM cert %s", client->cert_path);
    return -1;
  }

  BIO* key_bio = BIO_new_file(client->key_path, "rb");
  if (key_bio == NULL) {
    log_error("relay_client: cannot open key file %s", client->key_path);
    X509_free(cert);
    return -1;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, NULL, NULL, NULL);
  BIO_free(key_bio);
  if (key == NULL) {
    log_error("relay_client: cannot parse PEM key %s", client->key_path);
    X509_free(cert);
    return -1;
  }

  /* PKCS12_DEFAULT_IV was removed in OpenSSL 3.x, so the iteration/encoding
   * args are all 0 (library defaults). */
  PKCS12* p12 = PKCS12_create("offsquic", "offs", key, cert, NULL, 0, 0, 0, 0, 0);
  X509_free(cert);
  EVP_PKEY_free(key);
  if (p12 == NULL) {
    log_error("relay_client: PKCS12_create failed");
    return -1;
  }

  BIO* der_bio = BIO_new(BIO_s_mem());
  if (der_bio == NULL || i2d_PKCS12_bio(der_bio, p12) != 1) {
    log_error("relay_client: PKCS12 DER export failed");
    if (der_bio != NULL) BIO_free(der_bio);
    PKCS12_free(p12);
    return -1;
  }
  PKCS12_free(p12);
  char* der_ptr = NULL;
  long der_len = BIO_get_mem_data(der_bio, &der_ptr);
  CRYPT_DATA_BLOB pfx_blob = { (DWORD)der_len, (BYTE*)der_ptr };

  HCERTSTORE store = PFXImportCertStore(&pfx_blob, L"offsquic", 0);
  BIO_free(der_bio);
  if (store == NULL) {
    log_error("relay_client: PFXImportCertStore failed: %lu",
              (unsigned long)GetLastError());
    return -1;
  }

  PCCERT_CONTEXT context = CertEnumCertificatesInStore(store, NULL);
  if (context == NULL) {
    log_error("relay_client: imported cert store has no certificates: %lu",
              (unsigned long)GetLastError());
    CertCloseStore(store, 0);
    return -1;
  }

  client->win_cert_store = (void*)(ULONG_PTR)store;
  client->win_cert_context = (void*)(ULONG_PTR)context;
  cred_config->Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_CONTEXT;
  cred_config->CertificateContext = (QUIC_CERTIFICATE*)(ULONG_PTR)context;
  return 0;
}

/* Release the cert store + context and best-effort delete the CNG key
 * container PFXImportCertStore created. Must be called AFTER ConfigurationClose
 * (Schannel holds the context for the credential handle's lifetime). dwProvType
 * == 0 means CNG (delete via NCrypt); non-zero means a legacy CSP container. */
static void _relay_unload_windows_credential(relay_client_t* client) {
  PCCERT_CONTEXT context = (PCCERT_CONTEXT)client->win_cert_context;
  HCERTSTORE store = (HCERTSTORE)client->win_cert_store;
  if (context != NULL) {
    DWORD prov_len = 0;
    if (CertGetCertificateContextProperty(context, CERT_KEY_PROV_INFO_PROP_ID,
                                          NULL, &prov_len) && prov_len > 0) {
      BYTE* prov_buf = get_clear_memory(prov_len);
      if (prov_buf != NULL &&
          CertGetCertificateContextProperty(context, CERT_KEY_PROV_INFO_PROP_ID,
                                            prov_buf, &prov_len)) {
        CRYPT_KEY_PROV_INFO* prov = (CRYPT_KEY_PROV_INFO*)prov_buf;
        if (prov->dwProvType == 0) {
          NCRYPT_PROV_HANDLE hProvider = 0;
          if (NCryptOpenStorageProvider(&hProvider, prov->pwszProvName, 0)
              == ERROR_SUCCESS) {
            NCRYPT_KEY_HANDLE hKey = 0;
            if (NCryptOpenKey(hProvider, &hKey, prov->pwszContainerName,
                              prov->dwKeySpec, 0) == ERROR_SUCCESS) {
              NCryptDeleteKey(hKey, 0);  /* frees hKey */
            }
            NCryptFreeObject((NCRYPT_HANDLE)hProvider);
          }
        } else {
          HCRYPTPROV hProv = 0;
          CryptAcquireContextW(&hProv, prov->pwszContainerName,
                               prov->pwszProvName, prov->dwProvType,
                               CRYPT_DELETEKEYSET);
        }
      }
      free(prov_buf);
    }
    CertFreeCertificateContext(context);
    client->win_cert_context = NULL;
  }
  if (store != NULL) {
    CertCloseStore(store, 0);
    client->win_cert_store = NULL;
  }
}
#endif /* _WIN32 */

/* Defined after relay_client_connect; declared here because destroy uses it. */
static void _relay_client_abortive_shutdown(relay_client_t* client);

void relay_client_destroy(relay_client_t* client) {
  if (client == NULL) return;

  // Mark as shutting down so retry logic doesn't fire during cleanup
  client->shutdown_pending = 1;

  if (client->peer_verify != NULL) {
    peer_verify_ctx_destroy((peer_verify_ctx_t*)client->peer_verify);
    client->peer_verify = NULL;
  }

  if (ATOMIC_LOAD(&client->running)) {
    relay_client_disconnect(client);
  }

  _relay_client_abortive_shutdown(client);
  if (client->stream != NULL && client->msquic != NULL) {
    client->msquic->StreamClose(client->stream);
    client->stream = NULL;
  }
  if (client->connection != NULL && client->msquic != NULL) {
    client->msquic->ConnectionClose(client->connection);
    client->connection = NULL;
  }
  if (client->configuration != NULL && client->msquic != NULL) {
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
  }
#ifdef _WIN32
  _relay_unload_windows_credential(client);
#endif
  if (client->registration != NULL && client->msquic != NULL && client->owns_registration) {
    client->msquic->RegistrationClose(client->registration);
    client->registration = NULL;
  }

  offs_msquic_close();

  if (client->framer != NULL) {
    stream_framer_destroy(client->framer);
    client->framer = NULL;
  }
  if (client->loop != NULL) {
    pd_loop_destroy(client->loop);
  }
  if (client->cert_path != NULL) { free(client->cert_path); client->cert_path = NULL; }
  if (client->key_path != NULL) { free(client->key_path); client->key_path = NULL; }
  if (client->relay_host != NULL) { free(client->relay_host); client->relay_host = NULL; }
  _destroy_stack_destroy(client);
  actor_destroy(&client->actor);
  free(client);
}

int relay_client_connect(relay_client_t* client, const char* host, uint16_t port,
#ifdef HAS_MSQUIC
                          HQUIC shared_registration
#else
                          void* shared_registration
#endif
                          ) {
  if (client == NULL) return -1;

  // Store connection parameters for retry support
  if (host != NULL && host != client->relay_host) {
    // New host provided (not from a retry) — update the stored copy
    if (client->relay_host != NULL) {
      free(client->relay_host);
    }
    client->relay_host = strdup(host);
    if (client->relay_host == NULL) {
      log_error("relay_client: failed to allocate relay_host");
      return -1;
    }
  }
  client->relay_port = port;
  client->shared_registration = shared_registration;
  client->shutdown_pending = 0;

  QUIC_STATUS status;

  // Retained-credential path (OFFS-277): once a configuration with loaded
  // credentials exists, reconnects only dial — opening a NEW configuration
  // and re-loading the same PEM can fail with QUIC_STATUS_TLS_ERROR after a
  // transport death, which permanently orphaned clients at this vintage.
  if (client->configuration != NULL) {
    log_info("relay_client: reconnect dial with retained configuration");
    goto dial;
  }

  // Use shared registration if provided (avoids UDP socket conflicts when
  // a quic_listener is also active in the same process), otherwise create our own
  if (shared_registration != NULL) {
    client->registration = shared_registration;
    client->owns_registration = 0;
  } else {
    QUIC_REGISTRATION_CONFIG reg_config = {
      "offs_relay",
      QUIC_EXECUTION_PROFILE_LOW_LATENCY
    };
    if (QUIC_FAILED(status = client->msquic->RegistrationOpen(
            &reg_config, &client->registration))) {
      log_error("relay_client: RegistrationOpen failed: 0x%x", status);
      return -1;
    }
    client->owns_registration = 1;
  }

  QUIC_BUFFER alpn = { sizeof("offs_relay") - 1, (uint8_t*)"offs_relay" };

  // Open configuration (each connection type needs its own configuration for its ALPN)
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

  if (QUIC_FAILED(status = client->msquic->ConfigurationOpen(
          client->registration,
          &alpn,
          1,
          &settings,
          sizeof(settings),
          NULL,
          &client->configuration))) {
    log_error("relay_client: ConfigurationOpen failed: 0x%x", status);
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }

  // Load credentials — use cert/key if configured, otherwise self-signed/no-cert
  bool allow_secure = (client->network != NULL &&
                       client->network->authority != NULL &&
                       client->network->authority->allow_secure);
  QUIC_CREDENTIAL_CONFIG cred_config = {0};
#ifdef _WIN32
  /* Schannel/QUIC cannot read PEM certificate files, so the cert/key pair is
   * imported into a PCCERT_CONTEXT below (see _relay_load_windows_credential)
   * instead of being handed over as QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE. */
#else
  QUIC_CERTIFICATE_FILE cert_file = {0};
#endif
  if (client->cert_path && client->key_path) {
#ifndef _WIN32
    cert_file.CertificateFile = client->cert_path;
    cert_file.PrivateKeyFile = client->key_path;
    cred_config.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    cred_config.CertificateFile = &cert_file;
#endif
    if (client->peer_verify != NULL) {
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE
                       | QUIC_CREDENTIAL_FLAG_CLIENT;
      cred_config.CaCertificateFile = peer_verify_ctx_path(
          (peer_verify_ctx_t*)client->peer_verify);
    } else if (allow_secure) {
      log_error("relay_client: allow_secure=true but no CA configured — "
                "refusing to connect. Provide a CA certificate or set "
                "allow_secure=false.");
      client->msquic->ConfigurationClose(client->configuration);
      client->configuration = NULL;
      if (client->owns_registration) {
        client->msquic->RegistrationClose(client->registration);
      }
      client->registration = NULL;
      return -1;
    } else {
      log_info("relay_client: running without CA-based peer validation "
               "(allow_secure=false). Set allow_secure=true and configure a CA "
               "to require validated peer certificates.");
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_CLIENT
                       | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
  } else {
    if (client->peer_verify != NULL) {
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE
                       | QUIC_CREDENTIAL_FLAG_CLIENT;
      cred_config.CaCertificateFile = peer_verify_ctx_path(
          (peer_verify_ctx_t*)client->peer_verify);
    } else if (allow_secure) {
      log_error("relay_client: allow_secure=true but no CA configured — "
                "refusing to connect. Provide a CA certificate or set "
                "allow_secure=false.");
      client->msquic->ConfigurationClose(client->configuration);
      client->configuration = NULL;
      if (client->owns_registration) {
        client->msquic->RegistrationClose(client->registration);
      }
      client->registration = NULL;
      return -1;
    } else {
      log_info("relay_client: running without CA-based peer validation "
               "(allow_secure=false). Set allow_secure=true and configure a CA "
               "to require validated peer certificates.");
      cred_config.Flags = QUIC_CREDENTIAL_FLAG_CLIENT
                       | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
  }

#ifdef _WIN32
  if (client->cert_path && client->key_path &&
      _relay_load_windows_credential(client, &cred_config) != 0) {
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }
#endif

  if (QUIC_FAILED(status = client->msquic->ConfigurationLoadCredential(
          client->configuration,
          &cred_config))) {
    log_error("relay_client: ConfigurationLoadCredential failed: 0x%x", status);
#ifdef _WIN32
    _relay_unload_windows_credential(client);
#endif
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }

dial:
  // Start connection
  if (QUIC_FAILED(status = client->msquic->ConnectionOpen(
          client->registration,
          _relay_client_connection_callback,
          client,
          &client->connection))) {
    log_error("relay_client: ConnectionOpen failed: 0x%x", status);
#ifdef _WIN32
    _relay_unload_windows_credential(client);
#endif
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }

  // Set configuration on connection
  client->msquic->ConnectionSetConfiguration(client->connection, client->configuration);

  // Share the QUIC listener's UDP binding so the relay connection's source
  // port equals the QUIC listener port. This makes the relay-learned
  // reflexive address (public_ip:listener_port) the address that other nodes
  // can hole-punch to and reach the QUIC listener directly. Without this,
  // the relay connection uses an ephemeral source port, and hole punching to
  // that port reaches the relay socket, not the QUIC listener — so direct
  // QUIC after NAT traversal never succeeds.
  if (client->shared_registration != NULL) {
    uint8_t share_udp = TRUE;
    client->msquic->SetParam(client->connection,
                             QUIC_PARAM_CONN_SHARE_UDP_BINDING,
                             sizeof(share_udp), &share_udp);
  }

  // Create framer for stream data — must be ready before ConnectionStart
  // since data can arrive asynchronously once connected
  client->framer = stream_framer_create();
  if (client->framer == NULL) {
    log_error("relay_client: failed to create stream framer");
    client->msquic->ConnectionClose(client->connection);
    client->connection = NULL;
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }

  // Start connection to relay server
  if (QUIC_FAILED(status = client->msquic->ConnectionStart(
          client->connection,
          client->configuration,
          QUIC_ADDRESS_FAMILY_UNSPEC,
          host != NULL ? host : "127.0.0.1",
          port))) {
    log_error("relay_client: ConnectionStart failed: 0x%x", status);
    client->msquic->ConnectionClose(client->connection);
    client->connection = NULL;
    client->msquic->ConfigurationClose(client->configuration);
    client->configuration = NULL;
    if (client->owns_registration) {
      client->msquic->RegistrationClose(client->registration);
    }
    client->registration = NULL;
    return -1;
  }

  // Store relay address — currently write-only (no consumers). Two caveats
  // when a future consumer appears: (a) a hostname host (non-literal) leaves
  // the storage zeroed except sin_family=AF_INET — do not treat it as
  // populated; (b) link-local v6 literals get sin6_scope_id = 0, which is
  // unrouteable.
  memset(&client->relay_addr, 0, sizeof(client->relay_addr));
  if (host != NULL) {
    struct in6_addr in6;
    if (inet_pton(AF_INET6, host, &in6) == 1) {
      struct sockaddr_in6* addr6 = (struct sockaddr_in6*)&client->relay_addr;
      addr6->sin6_family = AF_INET6;
      memcpy(&addr6->sin6_addr, &in6, sizeof(in6));
      addr6->sin6_port = htons(port);
    } else {
      struct sockaddr_in* addr_in = (struct sockaddr_in*)&client->relay_addr;
      addr_in->sin_family = AF_INET;
      inet_pton(AF_INET, host, &addr_in->sin_addr);
      addr_in->sin_port = htons(port);
    }
  }

  // Start I/O thread, unless one already exists: the retry path (and any
  // re-connect behind a running thread) is dispatched ON this client's relay
  // I/O thread - its own pd_loop runs under the caller here, so spawning a
  // fresh thread would orphan the current one (which never exits, holding a
  // pd_loop + IOCP port) and accumulate a spinning thread + OS handles per
  // failed retry: a daemon with the relay down accumulated ~1,100 threads
  // over a night of 8-second retry cycles (2026-10-25).
  if (client->thread == NULL) {
    ATOMIC_STORE(&client->running, 1);
    client->thread = platform_thread_create(_relay_client_thread, client);
    if (client->thread == NULL) {
      ATOMIC_STORE(&client->running, 0);
      log_error("relay_client: platform_thread_create failed");
      return -1;
    }
  } else {
    ATOMIC_STORE(&client->running, 1);
  }

  log_info("relay_client: connecting to %s:%u", host != NULL ? host : "127.0.0.1", port);
  return 0;
}

/* Abortively shutdown the relay connection without waiting for a peer
 * acknowledgement. During teardown the relay may be black-holed: a
 * shutdown-flagged (graceful) close needs the peer's ack and waits on the
 * connection's configured timeout, which blocks the caller's thread for up
 * to the idle timeout — and the final registration drain behind it. The
 * silent flag tears the connection down locally; the subsequent
 * ConnectionClose completes promptly. */
static void _relay_client_abortive_shutdown(relay_client_t* client) {
  if (client->msquic != NULL && client->connection != NULL) {
    client->msquic->ConnectionShutdown(
        client->connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
  }
}

void relay_client_force_reconnect(relay_client_t* client) {
  if (client == NULL) return;
  /* Routed through the client's actor: the teardown + re-dial must run on
     the I/O thread where the pd_loop and msquic callback state are owned
     (see RELAY_CLIENT_RETRY). */
  message_t msg;
  memset(&msg, 0, sizeof(msg));
  msg.type = RELAY_CLIENT_FORCE_RECONNECT;
  msg.payload = NULL;
  msg.payload_destroy = NULL;
  if (actor_send(&client->actor, &msg) != 0) {
    log_error("relay_client: force reconnect enqueue failed");
  }
}

void relay_client_disconnect(relay_client_t* client) {
  if (client == NULL) return;
  client->shutdown_pending = 1;  // prevent retry during intentional disconnect
  ATOMIC_STORE(&client->running, 0);
  pd_loop_async_send(client->loop, NULL);
  platform_thread_join(client->thread);
  /* Clear the handle after the join so a later connect spawns a fresh I/O
     thread (the connect skips the spawn while a thread pointer exists -
     see the retry-path comment in relay_client_connect). */
  client->thread = NULL;

  _relay_client_abortive_shutdown(client);
  if (client->stream != NULL && client->msquic != NULL) {
    client->msquic->StreamClose(client->stream);
    client->stream = NULL;
  }
  if (client->connection != NULL && client->msquic != NULL) {
    client->msquic->ConnectionClose(client->connection);
    client->connection = NULL;
  }
  ATOMIC_STORE(&client->connected, 0);
}

void relay_client_dispatch(void* state, message_t* msg) {
  relay_client_t* client = (relay_client_t*)state;
  if (msg == NULL) return;

  switch (msg->type) {
    case RELAY_CLIENT_RETRY: {
      // Retry the relay connection after exponential backoff delay.
      // This is dispatched from the SHUTDOWN_COMPLETE callback via actor_send,
      // so it runs on the I/O thread where pd_loop is safe to use.
      relay_retry_payload_t* retry = (relay_retry_payload_t*)msg->payload;
      if (retry == NULL) break;
      unsigned long delay_ms = retry->delay_ms;
      /* No re-dial once the daemon is shutting down: a pending retry payload
         can fire during teardown and open a fresh QUIC connection to a
         black-holed relay; the final registration drain then waits on a
         connection no peer will ever finish and the service stop wedges
         until an external kill (OFFS daemon stack dump, 2026-10-21). */
      if (!ATOMIC_LOAD(&client->running) || client->shutdown_pending) {
        break;
      }
      log_info("relay_client: retrying connection to %s:%u (delayed %lums)",
               client->relay_host ? client->relay_host : "127.0.0.1",
               client->relay_port, delay_ms);
      platform_sleep_ms(delay_ms);
      /* The sleep can outlast a teardown: re-check before dialing so a stop
         never opens a fresh connection to a black-holed relay. */
      if (!ATOMIC_LOAD(&client->running) || client->shutdown_pending) {
        break;
      }
      if (relay_client_connect(client, client->relay_host, client->relay_port,
                               client->shared_registration) != 0) {
        /* A failed dial used to dead-end the ladder: no transport event
           fires after a failed ConnectionOpen, so reconnects stopped until
           process restart. Re-arm with the ladder's next backoff so a
           relay that comes back late still gets picked up. */
        if (client->backoff_attempt < RELAY_BACKOFF_MAX_ATTEMPT) {
          client->backoff_attempt++;
        }
        uint32_t failed_shift = client->backoff_attempt > 0
                                    ? client->backoff_attempt - 1
                                    : 0;
        unsigned long failed_delay =
            (client->backoff_attempt >= RELAY_BACKOFF_MAX_ATTEMPT)
                ? RELAY_BACKOFF_MAX_MS
                : (unsigned long)client->retry_delay_ms << failed_shift;
        if (failed_delay > RELAY_BACKOFF_MAX_MS) {
          failed_delay = RELAY_BACKOFF_MAX_MS;
        }
        relay_retry_payload_t* failed_payload =
            get_clear_memory(sizeof(relay_retry_payload_t));
        if (failed_payload != NULL) {
          failed_payload->delay_ms = failed_delay;
          message_t failed_msg;
          memset(&failed_msg, 0, sizeof(failed_msg));
          failed_msg.type = RELAY_CLIENT_RETRY;
          failed_msg.payload = failed_payload;
          failed_msg.payload_destroy = free;
          if (actor_send(&client->actor, &failed_msg) == 0) {
            log_info("relay_client: dial failed (attempt %u) — retry in %lums",
                     client->backoff_attempt, failed_delay);
          } else {
            free(failed_payload);
          }
        }
      }
      break;
    }
    case RELAY_CLIENT_SEND: {
      wire_relay_send_t* relay_send = (wire_relay_send_t*)msg->payload;
      if (relay_send == NULL) break;

      cbor_item_t* cbor = wire_relay_send_encode(relay_send);
      if (cbor == NULL) {
        log_error("relay_client: failed to encode RELAY_SEND CBOR");
        break;
      }

      size_t cbor_len = 0;
      unsigned char* cbor_data = NULL;
      cbor_serialize_alloc(cbor, &cbor_data, &cbor_len);
      cbor_decref(&cbor);

      if (cbor_data == NULL) {
        log_error("relay_client: failed to serialize RELAY_SEND CBOR");
        break;
      }

      QUIC_STATUS send_status = _relay_client_send_on_stream(client, cbor_data, cbor_len);
      if (QUIC_FAILED(send_status)) {
        log_error("relay_client: failed to send RELAY_SEND on stream");
      }
      free(cbor_data);
      break;
    }
    case RELAY_CLIENT_ADDR_REQUEST: {
      wire_addr_request_t* addr_request = (wire_addr_request_t*)msg->payload;
      if (addr_request == NULL) break;

      cbor_item_t* cbor = wire_addr_request_encode(addr_request);
      if (cbor == NULL) {
        log_error("relay_client: failed to encode ADDR_REQUEST CBOR");
        break;
      }

      size_t cbor_len = 0;
      unsigned char* cbor_data = NULL;
      cbor_serialize_alloc(cbor, &cbor_data, &cbor_len);
      cbor_decref(&cbor);

      if (cbor_data == NULL) {
        log_error("relay_client: failed to serialize ADDR_REQUEST CBOR");
        break;
      }

      QUIC_STATUS send_status = _relay_client_send_on_stream(client, cbor_data, cbor_len);
      if (QUIC_FAILED(send_status)) {
        log_error("relay_client: failed to send ADDR_REQUEST on stream");
      }
      free(cbor_data);
      break;
    }
    case RELAY_CLIENT_FORCE_RECONNECT: {
      /* Force hook: raw teardown then a re-dial on the retained
         configuration — the OFFS-277 reconnect chain. No app-shutdown
         semantics (app closes suppress the retry ladder): the raw
         ConnectionClose does not arm it, so we schedule the dial
         ourselves. The STREAM close is deferred to the destroy stack
         (OFFS-254 pattern — StreamClose must not run from the actor
         thread); the re-dial waits one short beat so it happens after
         the drain. */
      if (client->stream != NULL) {
        _destroy_stack_push_stream(client, client->stream);
        client->stream = NULL;
      }
      if (client->connection != NULL) {
        client->msquic->ConnectionClose(client->connection);
        client->connection = NULL;
      }
      if (client->framer != NULL) {
        stream_framer_destroy(client->framer);
        client->framer = NULL;
      }
      if (!ATOMIC_LOAD(&client->running) || client->shutdown_pending) {
        break;
      }
      relay_retry_payload_t* force_retry = get_clear_memory(sizeof(relay_retry_payload_t));
      if (force_retry != NULL) {
        force_retry->delay_ms = 200;
        message_t force_msg;
        memset(&force_msg, 0, sizeof(force_msg));
        force_msg.type = RELAY_CLIENT_RETRY;
        force_msg.payload = force_retry;
        force_msg.payload_destroy = free;
        actor_send(&client->actor, &force_msg);
      }
      break;
    }
    case RELAY_CLIENT_REBIND: {
      wire_relay_rebind_t* rebind = (wire_relay_rebind_t*)msg->payload;
      if (rebind == NULL) break;

      cbor_item_t* cbor = wire_relay_rebind_encode(rebind);
      if (cbor == NULL) {
        log_error("relay_client: failed to encode RELAY_REBIND CBOR");
        break;
      }

      size_t cbor_len = 0;
      unsigned char* cbor_data = NULL;
      cbor_serialize_alloc(cbor, &cbor_data, &cbor_len);
      cbor_decref(&cbor);

      if (cbor_data == NULL) {
        log_error("relay_client: failed to serialize RELAY_REBIND CBOR");
        break;
      }

      QUIC_STATUS send_status = _relay_client_send_on_stream(client, cbor_data, cbor_len);
      if (QUIC_FAILED(send_status)) {
        log_error("relay_client: failed to send RELAY_REBIND on stream");
      }
      free(cbor_data);
      break;
    }
    default:
      break;
  }
}

#else // !HAS_MSQUIC — stub implementations

#include <stdlib.h>

relay_client_t* relay_client_create(network_t* network, scheduler_pool_t* pool,
                                    uint8_t max_retries, uint32_t retry_delay_ms) {
  (void)network;
  (void)pool;
  (void)max_retries;
  (void)retry_delay_ms;
  return NULL;
}

void relay_client_destroy(relay_client_t* client) {
  (void)client;
}

int relay_client_connect(relay_client_t* client, const char* host, uint16_t port,
                          void* shared_registration) {
  (void)client;
  (void)host;
  (void)port;
  (void)shared_registration;
  return -1;
}

void relay_client_disconnect(relay_client_t* client) {
  (void)client;
}

void relay_client_force_reconnect(relay_client_t* client) {
  (void)client;
}

void relay_client_dispatch(void* state, message_t* msg) {
  (void)state;
  (void)msg;
}

#endif // HAS_MSQUIC