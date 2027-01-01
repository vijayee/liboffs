#include <gtest/gtest.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <linux/limits.h>
#include <string.h>

#include <string>
#include <vector>
#include <atomic>
#include <chrono>
#include <sstream>
#include <cstdlib>
#include <thread>
extern "C" {
#include "../src/Network/find_block.h"
}
#include <filesystem>

#include "test_control_protocol.h"

extern "C" {
#include "../tools/offs-ca/ca_ops.h"
}

extern "C" int node_main(int argc, char* argv[]);

/* Wire message type constants (must match src/Network/wire.h) */
static constexpr uint8_t WIRE_PING_VAL                = 1;
static constexpr uint8_t WIRE_PING_RESPONSE_VAL       = 2;
static constexpr uint8_t WIRE_PING_CAPACITY_VAL        = 3;
static constexpr uint8_t WIRE_PING_CAPACITY_RESPONSE_VAL = 4;
static constexpr uint8_t WIRE_PING_BLOCK_VAL           = 5;
static constexpr uint8_t WIRE_PING_BLOCK_RESPONSE_VAL  = 6;
static constexpr uint8_t WIRE_FIND_BLOCK_VAL           = 7;
static constexpr uint8_t WIRE_FIND_BLOCK_RESPONSE_VAL  = 8;
static constexpr uint8_t WIRE_FIND_NODE_VAL            = 9;
static constexpr uint8_t WIRE_FIND_NODE_RESPONSE_VAL   = 10;
static constexpr uint8_t WIRE_STORE_BLOCK_VAL          = 11;
static constexpr uint8_t WIRE_STORE_BLOCK_RESPONSE_VAL = 12;
static constexpr uint8_t WIRE_SEEKING_BLOCKS_VAL       = 13;
static constexpr uint8_t WIRE_SEEKING_BLOCKS_RESPONSE_VAL = 14;
static constexpr uint8_t WIRE_RANK_BLOCK_VAL           = 15;
static constexpr uint8_t WIRE_RECALL_BLOCK_VAL         = 16;
static constexpr uint8_t WIRE_RECALL_ACCEPT_VAL        = 17;
static constexpr uint8_t WIRE_RECALL_DECLINE_VAL       = 18;
static constexpr uint8_t WIRE_RATE_LIMITED_VAL          = 19;
static constexpr uint8_t WIRE_GOSSIP_VAL              = 21;
static constexpr uint8_t WIRE_GOSSIP_PULL_VAL          = 22;
static constexpr uint8_t WIRE_CLOSEST_NODES_VAL           = 23;
static constexpr uint8_t WIRE_CLOSEST_NODES_RESPONSE_VAL  = 24;
static constexpr uint8_t WIRE_MEASURE_NODES_VAL           = 25;
static constexpr uint8_t WIRE_MEASURE_NODES_RESPONSE_VAL  = 26;
static constexpr uint8_t WIRE_CLOSEST_NODES_PROGRESS_VAL  [[maybe_unused]] = 27;
static constexpr uint8_t WIRE_ANTI_ENTROPY_VAL            [[maybe_unused]] = 28;
static constexpr uint8_t WIRE_ANTI_ENTROPY_OFFER_VAL      [[maybe_unused]] = 29;
static constexpr uint8_t WIRE_ANTI_ENTROPY_RESPONSE_VAL   [[maybe_unused]] = 38;
static constexpr uint8_t WIRE_FIND_CANCEL_VAL             = 39;

/* Message direction constants (must match src/Network/message_log.h) */
static constexpr uint8_t MSG_DIRECTION_SENT_VAL      = 0;
static constexpr uint8_t MSG_DIRECTION_RECEIVED_VAL  = 1;
static constexpr uint8_t MSG_DIRECTION_FORWARDED_VAL = 2;

static std::string get_self_path() {
  char path[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (len > 0) {
    path[len] = '\0';
    return std::string(path);
  }
  return "./test_rpc_integration";
}

static std::string get_relay_path() {
  char self_path[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
  if (len > 0) {
    self_path[len] = '\0';
    std::string sp(self_path);
    auto pos = sp.rfind('/');
    if (pos != std::string::npos) {
      return sp.substr(0, pos) + "/../src/Network/Relay/offs_relay";
    }
  }
  return "./offs_relay";
}

static std::atomic<uint16_t> next_base_port{25000};

/* ---- Parsed event and Hebbian types ---- */

struct MessageEvent {
  uint8_t type;
  uint8_t direction;
  std::string peer_id;
  uint64_t message_id;
  std::string hash_prefix;
  uint8_t result;
  float hebbian_weight;
  size_t index;
};

struct HebbianEntry {
  std::string node_id;
  float weight;
};

/* ---- Parsed Phase 0 churn state ---- */

struct ChurnCounters {
  uint64_t find_requested = 0;
  uint64_t find_hops_forwarded = 0;
  uint64_t duplicate_query_arrivals = 0;
  uint64_t store_requests = 0;
  uint64_t store_acks = 0;
  uint64_t ttl_expiries = 0;
  uint64_t not_found_notifies = 0;
  uint64_t block_reply_events = 0;
  uint64_t bg_rx_bytes = 0;
  uint64_t bg_tx_bytes = 0;
  uint64_t store_ops_started = 0;
  uint64_t store_ops_zero_acks = 0;
  /* Phase 0 slice 3: route-choice + ring-lifecycle counters (wire order
     matches the stats struct additions). */
  uint64_t route_sel_connmgr = 0;
  uint64_t route_sel_eabf = 0;
  uint64_t route_sel_ring = 0;
  uint64_t route_sel_flood = 0;
  uint64_t route_rej_dedup = 0;
  uint64_t route_rej_weight = 0;
  uint64_t route_rej_relay = 0;
  uint64_t route_rej_liveness = 0;
  uint64_t route_rej_other = 0;
  uint64_t ring_admissions_unmeasured = 0;
  uint64_t ring_insert_dropped_full = 0;
  uint64_t closest_cache_short_circuit = 0;
  uint64_t found_dup_relays_dropped = 0;
  uint64_t find_cancels_sent = 0;
  uint64_t find_cancels_relayed = 0;
  uint64_t ring_rebins = 0;
  std::vector<std::string> records;
  /* Store-lifecycle records (6 colon-separated fields). */
  std::vector<std::string> store_records;
};

namespace {

/* Parse the CHURN_RESP line emitted by handle_churn_cmd.
   Format: CHURN_RESP <28 pipe-separated counters>|<msg_id_hex>:<reason_char>:
   <hops>:<dups>;...|<msg_id>:<reason_char>:<acks>:<decls>:<need>:<hops>;...
   — the record lists ride after the final pipe; store records carry 6
   colon-separated fields vs 4 for lookup records. */
ChurnCounters parse_churn_response(const std::string& response_text) {
  ChurnCounters counters;
  std::istringstream tag_stream(response_text);
  std::string tag;
  std::string payload;
  std::getline(tag_stream, tag, ' ');
  std::getline(tag_stream, payload);
  if (tag.find("CHURN_RESP") == std::string::npos) return counters;

  std::istringstream fields(payload);
  std::string field;
  for (int field_index = 0;
       field_index < 28 && std::getline(fields, field, '|'); field_index++) {
    uint64_t value = strtoull(field.c_str(), nullptr, 10);
    switch (field_index) {
      case 0: counters.find_requested = value; break;
      case 1: counters.find_hops_forwarded = value; break;
      case 2: counters.duplicate_query_arrivals = value; break;
      case 3: counters.store_requests = value; break;
      case 4: counters.store_acks = value; break;
      case 5: counters.ttl_expiries = value; break;
      case 6: counters.not_found_notifies = value; break;
      case 7: counters.block_reply_events = value; break;
      case 8: counters.bg_rx_bytes = value; break;
      case 9: counters.bg_tx_bytes = value; break;
      case 10: counters.store_ops_started = value; break;
      case 11: counters.store_ops_zero_acks = value; break;
      case 12: counters.route_sel_connmgr = value; break;
      case 13: counters.route_sel_eabf = value; break;
      case 14: counters.route_sel_ring = value; break;
      case 15: counters.route_sel_flood = value; break;
      case 16: counters.route_rej_dedup = value; break;
      case 17: counters.route_rej_weight = value; break;
      case 18: counters.route_rej_relay = value; break;
      case 19: counters.route_rej_liveness = value; break;
      case 20: counters.route_rej_other = value; break;
      case 21: counters.ring_admissions_unmeasured = value; break;
      case 22: counters.ring_insert_dropped_full = value; break;
      case 23: counters.closest_cache_short_circuit = value; break;
      case 24: counters.found_dup_relays_dropped = value; break;
      case 25: counters.find_cancels_sent = value; break;
      case 26: counters.find_cancels_relayed = value; break;
      case 27: counters.ring_rebins = value; break;
      default: break;
    }
  }
  /* Whatever remains past the counter fields holds the record lists. */
  std::string record_section;
  std::getline(fields, record_section);
  std::istringstream record_stream(record_section);
  std::string record;
  while (std::getline(record_stream, record, ';')) {
    if (record.empty()) continue;
    /* Classify by colon count: store records have 6 fields, lookups 4. */
    int colon_count = 0;
    for (char record_char : record) {
      if (record_char == ':') colon_count++;
    }
    if (colon_count == 5) {
      counters.store_records.push_back(record);
    } else {
      counters.records.push_back(record);
    }
  }
  return counters;
}

/* A parsed store-lifecycle record: "<msg_id_hex>:<reason_char>:<acks>:<decls>:
   <need>:<hops>" (reason chars O/Open C/Completed T/Timeout H/No-Hops
   A/Aborted-no-data — must match test_node_main.c's store reason chars). */
struct StoreRecord {
  std::string reason;
  uint64_t acks = 0;
  uint64_t declines = 0;
  uint64_t needed = 0;
  uint64_t hops = 0;
};

static bool parse_store_record(const std::string& record, StoreRecord& out) {
  std::istringstream field_stream(record);
  std::string msg_id, acks, decls, need, hops;
  if (!std::getline(field_stream, msg_id, ':') ||
      !std::getline(field_stream, out.reason, ':') ||
      !std::getline(field_stream, acks, ':') ||
      !std::getline(field_stream, decls, ':') ||
      !std::getline(field_stream, need, ':') ||
      !std::getline(field_stream, hops)) {
    return false;
  }
  out.acks = strtoull(acks.c_str(), nullptr, 10);
  out.declines = strtoull(decls.c_str(), nullptr, 10);
  out.needed = strtoull(need.c_str(), nullptr, 10);
  out.hops = strtoull(hops.c_str(), nullptr, 10);
  return true;
}

}  // namespace

/* ---- Per-process descriptor (for relay) ---- */

struct Process {
  pid_t pid = -1;
  uint16_t control_port = 0;
  int control_fd = -1;
  std::string cache_dir;
};

/* ---- Per-node process descriptor ---- */

struct TopologyNode {
  pid_t pid = -1;
  uint16_t control_port = 0;
  int control_fd = -1;
  std::string node_id;
  uint32_t endpoint_id = 0;
  std::string cache_dir;
};

/* ---- Test fixture ---- */

class RpcIntegrationTest : public ::testing::Test {
protected:
  Process relay;
  std::vector<TopologyNode> nodes;
  uint16_t base_port;
  std::string test_dir;
  std::string cert_path;
  std::string key_path;

  void SetUp() override {
    base_port = next_base_port.fetch_add(100);
    std::ostringstream dir_stream;
    dir_stream << "/tmp/test_rpc_" << getpid() << "_" << base_port;
    test_dir = dir_stream.str();
    std::filesystem::create_directories(test_dir);
    generate_test_certs();
    relay.pid = -1;
    relay.control_port = 0;
    relay.control_fd = -1;
  }

  void TearDown() override {
    for (auto& node : nodes) {
      if (node.control_fd >= 0) {
        send_command(node.control_fd, CTRL_SHUTDOWN);
        close(node.control_fd);
        node.control_fd = -1;
      }
      if (node.pid > 0) {
        int status = 0;
        for (int attempt = 0; attempt < 20; attempt++) {
          if (waitpid(node.pid, &status, WNOHANG) != 0) {
            node.pid = -1;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (node.pid > 0) {
          kill(node.pid, SIGKILL);
          waitpid(node.pid, &status, 0);
          node.pid = -1;
        }
      }
      if (!node.cache_dir.empty()) {
        std::filesystem::remove_all(node.cache_dir);
      }
    }
    nodes.clear();

    if (relay.pid > 0) {
      kill(relay.pid, SIGTERM);
      int status = 0;
      for (int attempt = 0; attempt < 10; attempt++) {
        if (waitpid(relay.pid, &status, WNOHANG) != 0) {
          relay.pid = -1;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (relay.pid > 0) {
        kill(relay.pid, SIGKILL);
        waitpid(relay.pid, &status, 0);
        relay.pid = -1;
      }
    }

    if (!test_dir.empty()) {
      std::filesystem::remove_all(test_dir);
    }
  }

  void generate_test_certs() {
    cert_path = test_dir + "/test_cert.pem";
    key_path = test_dir + "/test_key.pem";
    int rc = ca_generate("/CN=liboffs-test", 1, "rsa",
                         cert_path.c_str(), key_path.c_str());
    ASSERT_EQ(rc, 0) << "Failed to generate test certificates";
  }

  void start_relay(uint16_t port) {
    pid_t pid = fork();
    ASSERT_NE(pid, -1) << "fork failed: " << strerror(errno);
    if (pid == 0) {
      std::string port_str = std::to_string(port);
      std::string relay_path = get_relay_path();
      /* No CA is provisioned for the integration relay; the relay now
       * defaults to allow_secure=false (no CA validation). */
      execl(relay_path.c_str(), "offs_relay", "--port", port_str.c_str(),
            "--cert", cert_path.c_str(), "--key", key_path.c_str(),
            nullptr);
      _exit(1);
    }
    relay.pid = pid;
    relay.control_port = port;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }

  void start_node(uint16_t node_port, uint16_t control_port,
                  uint16_t relay_port, const std::string& cache_dir) {
    /* Generate unique key pair per node so each has a distinct identity */
    std::string node_cert = cache_dir + "/node_cert.pem";
    std::string node_key = cache_dir + "/node_key.pem";
    int rc = ca_generate("/CN=liboffs-test-node", 1, "rsa",
                         node_cert.c_str(), node_key.c_str());
    ASSERT_EQ(rc, 0) << "Failed to generate node certificate";

    pid_t pid = fork();
    ASSERT_NE(pid, -1) << "fork failed: " << strerror(errno);
    if (pid == 0) {
      std::string np = std::to_string(node_port);
      std::string cp = std::to_string(control_port);
      std::string rp = std::to_string(relay_port);
      std::string self = get_self_path();
      execl(self.c_str(),
            "test_rpc_integration",
            "--mode=node",
            "--port", np.c_str(),
            "--control-port", cp.c_str(),
            "--cache-dir", cache_dir.c_str(),
            "--relay-host", "127.0.0.1",
            "--relay-port", rp.c_str(),
            "--cert", node_cert.c_str(),
            "--key", node_key.c_str(),
            nullptr);
      _exit(1);
    }

    TopologyNode node;
    node.pid = pid;
    node.control_port = control_port;
    node.cache_dir = cache_dir;

    nodes.push_back(node);

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int fd = connect_control_socket(control_port);
    if (fd < 0) {
      ADD_FAILURE() << "Failed to connect control socket on port " << control_port;
      return;
    }
    nodes.back().control_fd = fd;
  }

  void start_node_no_relay(uint16_t node_port, uint16_t control_port,
                            const std::string& cache_dir) {
    /* Generate unique key pair per node so each has a distinct identity */
    std::string node_cert = cache_dir + "/node_cert.pem";
    std::string node_key = cache_dir + "/node_key.pem";
    int rc = ca_generate("/CN=liboffs-test-node", 1, "rsa",
                         node_cert.c_str(), node_key.c_str());
    ASSERT_EQ(rc, 0) << "Failed to generate node certificate";

    pid_t pid = fork();
    ASSERT_NE(pid, -1) << "fork failed: " << strerror(errno);
    if (pid == 0) {
      std::string np = std::to_string(node_port);
      std::string cp = std::to_string(control_port);
      std::string self = get_self_path();
      execl(self.c_str(),
            "test_rpc_integration",
            "--mode=node",
            "--port", np.c_str(),
            "--control-port", cp.c_str(),
            "--cache-dir", cache_dir.c_str(),
            "--cert", node_cert.c_str(),
            "--key", node_key.c_str(),
            nullptr);
      _exit(1);
    }

    TopologyNode node;
    node.pid = pid;
    node.control_port = control_port;
    node.cache_dir = cache_dir;

    nodes.push_back(node);

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int fd = connect_control_socket(control_port);
    if (fd < 0) {
      ADD_FAILURE() << "Failed to connect control socket (no relay) on port " << control_port;
      return;
    }
    nodes.back().control_fd = fd;
  }

  std::string send_command(int control_fd, const std::string& cmd) {
    std::string message = cmd + "\n";
    ssize_t written = write(control_fd, message.c_str(), message.size());
    if (written < 0) {
      return "ERROR write failed: " + std::string(strerror(errno));
    }

    char buf[8192];
    std::string response;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

    while (std::chrono::steady_clock::now() < deadline) {
      fd_set read_fds;
      FD_ZERO(&read_fds);
      FD_SET(control_fd, &read_fds);

      struct timeval timeout;
      timeout.tv_sec = 1;
      timeout.tv_usec = 0;

      int select_result = select(control_fd + 1, &read_fds, NULL, NULL, &timeout);
      if (select_result < 0) {
        return "ERROR select failed: " + std::string(strerror(errno));
      }
      if (select_result == 0) {
        continue;
      }

      ssize_t bytes_read = read(control_fd, buf, sizeof(buf) - 1);
      if (bytes_read <= 0) {
        return "ERROR read failed: " + std::string(strerror(errno));
      }
      buf[bytes_read] = '\0';
      response += buf;

      if (response.find('\n') != std::string::npos) {
        break;
      }
    }

    while (!response.empty() && (response.back() == '\n' || response.back() == '\r')) {
      response.pop_back();
    }
    return response;
  }

  bool wait_for_ready(int control_fd, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      std::string response = send_command(control_fd, CTRL_STATUS);
      if (response.find(CTRL_RESP_STATUS) == 0) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return false;
  }

  bool wait_for_relay(int control_fd, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      std::string response = send_command(control_fd, CTRL_STATUS);
      if (response.find("relay=connected") != std::string::npos) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return false;
  }

  bool wait_for_peers(int control_fd, size_t target_count, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      std::string response = send_command(control_fd, CTRL_STATUS);
      std::string prefix = "peers=";
      size_t pos = response.find(prefix);
      if (pos != std::string::npos) {
        size_t start = pos + prefix.length();
        size_t end = response.find(' ', start);
        if (end == std::string::npos) end = response.length();
        size_t count = (size_t)std::stoul(response.substr(start, end - start));
        if (count >= target_count) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return false;
  }

  static uint32_t parse_endpoint_from_status(const std::string& status) {
    const std::string prefix = "endpoint=";
    size_t pos = status.find(prefix);
    if (pos == std::string::npos) return 0;
    return (uint32_t)std::stoul(status.substr(pos + prefix.length()));
  }

  static std::string parse_node_id_from_status(const std::string& status) {
    const std::string prefix = "node_id=";
    size_t pos = status.find(prefix);
    if (pos == std::string::npos) return "";
    size_t end = status.find(' ', pos + prefix.length());
    if (end == std::string::npos) end = status.length();
    return status.substr(pos + prefix.length(), end - pos - prefix.length());
  }

  /* ---- Topology helpers ---- */

  std::vector<TopologyNode> make_chain(int count) {
    std::vector<TopologyNode> topology;
    uint16_t relay_port = base_port + 90;

    start_relay(relay_port);

    for (int idx = 0; idx < count; idx++) {
      uint16_t node_port = base_port + idx;
      uint16_t ctrl_port = base_port + 10 + idx;
      std::string cache = test_dir + "/cache_" + std::to_string(idx);
      std::filesystem::create_directories(cache);
      start_node(node_port, ctrl_port, relay_port, cache);
      EXPECT_GT(nodes.back().pid, 0);
      EXPECT_GE(nodes.back().control_fd, 0);
    }

    /* Wait for all nodes to connect to relay */
    for (size_t idx = 0; idx < (size_t)count; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      EXPECT_TRUE(wait_for_relay(nodes[node_idx].control_fd))
          << "Node " << idx << " failed to connect to relay";
    }

    /* Extract node IDs and endpoint IDs from all nodes (poll for a
       non-zero endpoint — the just-connected relay client may still be
       publishing its registration; see make_full_mesh). */
    for (int idx = 0; idx < count; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      std::string status;
      for (int poll_attempt = 0; poll_attempt < 60; poll_attempt++) {
        status = send_command(nodes[node_idx].control_fd, CTRL_STATUS);
        if (parse_endpoint_from_status(status) != 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
      nodes[node_idx].node_id = parse_node_id_from_status(status);
      nodes[node_idx].endpoint_id = parse_endpoint_from_status(status);
      EXPECT_FALSE(nodes[node_idx].node_id.empty())
          << "Node " << idx << " has empty node_id";
      EXPECT_NE(nodes[node_idx].endpoint_id, 0u)
          << "Node " << idx << " has zero endpoint_id";
    }

    /* Connect adjacent nodes as peers via relay */
    for (int idx = 0; idx < count - 1; idx++) {
      size_t left = nodes.size() - count + idx;
      size_t right = nodes.size() - count + idx + 1;

      /* Left learns about Right */
      send_command(nodes[left].control_fd,
          std::string(CTRL_ADD_PEER) + " " + nodes[right].node_id + " " +
          std::to_string(nodes[right].endpoint_id));
      /* Right learns about Left */
      send_command(nodes[right].control_fd,
          std::string(CTRL_ADD_PEER) + " " + nodes[left].node_id + " " +
          std::to_string(nodes[left].endpoint_id));
    }

    /* Wait for peers to connect */
    for (int idx = 0; idx < count - 1; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      EXPECT_TRUE(wait_for_peers(nodes[node_idx].control_fd, 1))
          << "Node " << idx << " failed to get peer";
    }

    /* Copy node descriptors to return vector */
    for (int idx = 0; idx < count; idx++) {
      topology.push_back(nodes[nodes.size() - count + idx]);
    }
    return topology;
  }

  std::vector<TopologyNode> make_full_mesh(int count) {
    std::vector<TopologyNode> topology;
    uint16_t relay_port = base_port + 90;

    start_relay(relay_port);

    for (int idx = 0; idx < count; idx++) {
      uint16_t node_port = base_port + idx;
      uint16_t ctrl_port = base_port + 10 + idx;
      std::string cache = test_dir + "/cache_" + std::to_string(idx);
      std::filesystem::create_directories(cache);
      start_node(node_port, ctrl_port, relay_port, cache);
      EXPECT_GT(nodes.back().pid, 0);
      EXPECT_GE(nodes.back().control_fd, 0);
    }

    /* Wait for all nodes to connect to relay */
    for (int idx = 0; idx < count; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      EXPECT_TRUE(wait_for_relay(nodes[node_idx].control_fd))
          << "Node " << idx << " failed to connect to relay";
    }

    /* Extract node IDs and endpoint IDs. Poll for a non-zero endpoint: a
       relay client that just connected may still be publishing its
       registration (the ADDR_RESPONSE stretch is 30x slower under
       valgrind, and a zero endpoint later breaks ADD_PEER routing — the
       relay then bounces "dest endpoint 0 not found"). */
    for (int idx = 0; idx < count; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      std::string status;
      for (int poll_attempt = 0; poll_attempt < 60; poll_attempt++) {
        status = send_command(nodes[node_idx].control_fd, CTRL_STATUS);
        if (parse_endpoint_from_status(status) != 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
      nodes[node_idx].node_id = parse_node_id_from_status(status);
      nodes[node_idx].endpoint_id = parse_endpoint_from_status(status);
      EXPECT_FALSE(nodes[node_idx].node_id.empty())
          << "Node " << idx << " has empty node_id";
      EXPECT_NE(nodes[node_idx].endpoint_id, 0u)
          << "Node " << idx << " has zero endpoint_id";
    }

    /* Connect every node pair as peers via relay */
    for (int idx = 0; idx < count; idx++) {
      for (int jdx = idx + 1; jdx < count; jdx++) {
        size_t left = nodes.size() - count + idx;
        size_t right = nodes.size() - count + jdx;

        send_command(nodes[left].control_fd,
            std::string(CTRL_ADD_PEER) + " " + nodes[right].node_id + " " +
            std::to_string(nodes[right].endpoint_id));
        send_command(nodes[right].control_fd,
            std::string(CTRL_ADD_PEER) + " " + nodes[left].node_id + " " +
            std::to_string(nodes[left].endpoint_id));
      }
    }

    /* Wait for all peers to connect */
    for (int idx = 0; idx < count; idx++) {
      size_t node_idx = nodes.size() - count + idx;
      EXPECT_TRUE(wait_for_peers(nodes[node_idx].control_fd, count - 1))
          << "Node " << idx << " failed to get all peers";
    }

    /* Copy node descriptors to return vector */
    for (int idx = 0; idx < count; idx++) {
      topology.push_back(nodes[nodes.size() - count + idx]);
    }
    return topology;
  }

  /* ---- Diamond topology: A-B-D, A-C-D ---- */

  std::vector<TopologyNode> make_diamond() {
    std::vector<TopologyNode> topology;
    uint16_t relay_port = base_port + 90;

    start_relay(relay_port);

    /* Start 4 nodes: A, B, C, D */
    for (int idx = 0; idx < 4; idx++) {
      uint16_t node_port = base_port + idx;
      uint16_t ctrl_port = base_port + 10 + idx;
      std::string cache = test_dir + "/cache_" + std::to_string(idx);
      std::filesystem::create_directories(cache);
      start_node(node_port, ctrl_port, relay_port, cache);
      EXPECT_GT(nodes.back().pid, 0);
      EXPECT_GE(nodes.back().control_fd, 0);
    }

    /* Wait for all nodes to connect to relay */
    for (int idx = 0; idx < 4; idx++) {
      size_t node_idx = nodes.size() - 4 + idx;
      EXPECT_TRUE(wait_for_relay(nodes[node_idx].control_fd))
          << "Node " << idx << " failed to connect to relay";
    }

    /* Extract node IDs and endpoint IDs (poll for a non-zero endpoint —
       the just-connected relay client may still be publishing its
       registration; see make_full_mesh). */
    for (int idx = 0; idx < 4; idx++) {
      size_t node_idx = nodes.size() - 4 + idx;
      std::string status;
      for (int poll_attempt = 0; poll_attempt < 60; poll_attempt++) {
        status = send_command(nodes[node_idx].control_fd, CTRL_STATUS);
        if (parse_endpoint_from_status(status) != 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
      nodes[node_idx].node_id = parse_node_id_from_status(status);
      nodes[node_idx].endpoint_id = parse_endpoint_from_status(status);
      EXPECT_FALSE(nodes[node_idx].node_id.empty())
          << "Node " << idx << " has empty node_id";
      EXPECT_NE(nodes[node_idx].endpoint_id, 0u)
          << "Node " << idx << " has zero endpoint_id";
    }

    /* Indices: A=0, B=1, C=2, D=3 */
    size_t A = nodes.size() - 4;
    size_t B = nodes.size() - 3;
    size_t C = nodes.size() - 2;
    size_t D = nodes.size() - 1;

    /* Connect: A-B, A-C, B-D, C-D */
    auto add_peer_pair = [&](size_t from, size_t to) {
      send_command(nodes[from].control_fd,
          std::string(CTRL_ADD_PEER) + " " + nodes[to].node_id + " " +
          std::to_string(nodes[to].endpoint_id));
      send_command(nodes[to].control_fd,
          std::string(CTRL_ADD_PEER) + " " + nodes[from].node_id + " " +
          std::to_string(nodes[from].endpoint_id));
    };

    add_peer_pair(A, B);
    add_peer_pair(A, C);
    add_peer_pair(B, D);
    add_peer_pair(C, D);

    /* Wait for peers */
    EXPECT_TRUE(wait_for_peers(nodes[A].control_fd, 2)) << "A should have 2 peers";
    EXPECT_TRUE(wait_for_peers(nodes[B].control_fd, 2)) << "B should have 2 peers";
    EXPECT_TRUE(wait_for_peers(nodes[C].control_fd, 2)) << "C should have 2 peers";
    EXPECT_TRUE(wait_for_peers(nodes[D].control_fd, 2)) << "D should have 2 peers";

    for (int idx = 0; idx < 4; idx++) {
      topology.push_back(nodes[nodes.size() - 4 + idx]);
    }
    return topology;
  }

  /* ---- Event and Hebbian query helpers ---- */

  std::vector<MessageEvent> get_events(int control_fd, size_t after_cursor = 0) {
    std::vector<MessageEvent> result;
    std::string cmd = CTRL_GET_EVENTS;
    if (after_cursor > 0) {
      cmd += " " + std::to_string(after_cursor);
    }
    std::string response = send_command(control_fd, cmd);

    if (response.find(CTRL_RESP_EVENTS) != 0) {
      return result;
    }

    /* Format: EVENTS <total_count>|<index>:<type>,<dir>,<peer_id>,<msg_id>,<hash_prefix>,<result>,<hebbian>;... */
    size_t pipe_pos = response.find('|');
    if (pipe_pos == std::string::npos) return result;

    std::string entries = response.substr(pipe_pos + 1);
    if (entries.empty()) return result;

    std::istringstream entry_stream(entries);
    std::string entry;
    while (std::getline(entry_stream, entry, ';')) {
      if (entry.empty()) continue;

      /* Split on ':' to get index:fields */
      size_t colon_pos = entry.find(':');
      if (colon_pos == std::string::npos) continue;

      MessageEvent ev;
      ev.index = (size_t)std::stoul(entry.substr(0, colon_pos));
      std::string fields = entry.substr(colon_pos + 1);

      /* Parse comma-separated fields: type,dir,peer_id,msg_id,hash_prefix,result,hebbian */
      std::istringstream field_stream(fields);
      std::string field;
      std::vector<std::string> parts;
      while (std::getline(field_stream, field, ',')) {
        parts.push_back(field);
      }

      if (parts.size() >= 7) {
        ev.type = (uint8_t)std::stoul(parts[0]);
        ev.direction = (uint8_t)std::stoul(parts[1]);
        ev.peer_id = parts[2];
        ev.message_id = std::stoull(parts[3]);
        ev.hash_prefix = parts[4];
        ev.result = (uint8_t)std::stoul(parts[5]);
        ev.hebbian_weight = std::stof(parts[6]);
        result.push_back(ev);
      }
    }

    return result;
  }

  /* RING_RESP <count>|<id>:<w>;... — wait for the given peer to be a ring
     member of the queried node with a weight at or above the store/find
     candidate gates. */
  static bool ring_entry_ready(const std::string& ring_response,
                               const std::string& peer_id) {
    const float min_weight = FIND_BLOCK_MIN_WEIGHT;
    size_t pipe_pos = ring_response.find('|');
    if (pipe_pos == std::string::npos) return false;

    std::istringstream entry_stream(ring_response.substr(pipe_pos + 1));
    std::string entry;
    while (std::getline(entry_stream, entry, ';')) {
      size_t colon_pos = entry.find(':');
      if (colon_pos == std::string::npos) continue;
      if (entry.substr(0, colon_pos) != peer_id) continue;
      float weight = std::strtof(entry.substr(colon_pos + 1).c_str(), NULL);
      return weight >= min_weight;
    }
    return false;
  }

  std::vector<HebbianEntry> get_hebbian(int control_fd) {
    std::vector<HebbianEntry> result;
    std::string response = send_command(control_fd, CTRL_HEBBIAN);

    if (response.find(CTRL_RESP_HEBBIAN) != 0) {
      return result;
    }

    /* Format: HEBBIAN_RESP <count>|<node_id>:<weight>;... */
    size_t pipe_pos = response.find('|');
    if (pipe_pos == std::string::npos) return result;

    std::string entries = response.substr(pipe_pos + 1);
    if (entries.empty()) return result;

    std::istringstream entry_stream(entries);
    std::string entry;
    while (std::getline(entry_stream, entry, ';')) {
      if (entry.empty()) continue;

      size_t colon_pos = entry.find(':');
      if (colon_pos == std::string::npos) continue;

      HebbianEntry he;
      he.node_id = entry.substr(0, colon_pos);
      he.weight = std::stof(entry.substr(colon_pos + 1));
      result.push_back(he);
    }

    return result;
  }

  /* Poll a node's churn state until a closed ring record with a reason char
     in the accepted set appears (records are
     "<msg_id_hex>:<reason_char>:<hops>:<dups>"). Returns the last parsed
     ChurnCounters (records included). */
  ChurnCounters wait_for_closed_record(int control_fd,
                                       const std::string& reasons,
                                       int max_seconds) {
    ChurnCounters counters;
    for (int second = 0; second < max_seconds; second++) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      counters = parse_churn_response(send_command(control_fd, CTRL_CHURN));
      for (const std::string& record : counters.records) {
        size_t reason_position = record.find(':');
        size_t second_colon = record.find(':', reason_position + 1);
        if (reason_position != std::string::npos &&
            second_colon != std::string::npos &&
            reasons.find(record[reason_position + 1]) != std::string::npos) {
          return counters;
        }
      }
    }
    return counters;
  }

  /* Poll a node's churn store records until a CLOSED (finalized) store
     record with a reason char in `reasons` appears (OPEN records are
     in-flight). Returns the matched record string ("" on timeout) and, via
     `counters_out`, the last parsed ChurnCounters — Phase 1 §9: the origin's
     store record is where the finalized accepted/holder count is reported. */
  std::string wait_for_store_record(int control_fd,
                                    const std::string& reasons,
                                    int max_seconds,
                                    ChurnCounters* counters_out) {
    ChurnCounters counters;
    for (int second = 0; second < max_seconds; second++) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      counters = parse_churn_response(send_command(control_fd, CTRL_CHURN));
      for (const std::string& record : counters.store_records) {
        StoreRecord parsed;
        if (parse_store_record(record, parsed) &&
            !parsed.reason.empty() &&
            reasons.find(parsed.reason) != std::string::npos) {
          if (counters_out != nullptr) *counters_out = counters;
          return record;
        }
      }
    }
    if (counters_out != nullptr) *counters_out = counters;
    return "";
  }

  /* GET capacity from a node (CTRL_SET_CAPACITY round-trips as capacity=). */
  bool set_node_capacity(int control_fd, float capacity) {
    std::ostringstream command;
    command << CTRL_SET_CAPACITY << " " << capacity;
    std::string response = send_command(control_fd, command.str());
    return response.find(CTRL_RESP_OK) == 0;
  }

  /* Parse the block count from a STATUS response
     ("STATUS node_id=<id> peers=<n> blocks=<n> ..."). */
  size_t parse_blocks_from_status(const std::string& response) {
    size_t position = response.find("blocks=");
    if (position == std::string::npos) return 0;
    return strtoull(response.c_str() + position + 7, nullptr, 10);
  }

  void clear_events(int control_fd) {
    send_command(control_fd, CTRL_CLEAR_EVENTS);
  }

  bool has_event(const std::vector<MessageEvent>& events,
                 uint8_t direction, uint8_t type,
                 const std::string& peer_id = "",
                 uint8_t result = 255) {
    for (const auto& ev : events) {
      if (ev.direction != direction) continue;
      if (ev.type != type) continue;
      if (!peer_id.empty() && ev.peer_id != peer_id) continue;
      if (result != 255 && ev.result != result) continue;
      return true;
    }
    return false;
  }

  size_t count_events(const std::vector<MessageEvent>& events,
                      uint8_t direction, uint8_t type) {
    size_t count = 0;
    for (const auto& ev : events) {
      if (ev.direction == direction && ev.type == type) {
        count++;
      }
    }
    return count;
  }

  bool hebbian_increased(const std::vector<HebbianEntry>& before,
                         const std::vector<HebbianEntry>& after,
                         const std::string& peer_id,
                         float min_delta = 0.001f) {
    float before_weight = 0.0f;
    float after_weight = 0.0f;
    bool found_before = false;
    bool found_after = false;

    for (const auto& entry : before) {
      if (entry.node_id == peer_id) {
        before_weight = entry.weight;
        found_before = true;
        break;
      }
    }
    for (const auto& entry : after) {
      if (entry.node_id == peer_id) {
        after_weight = entry.weight;
        found_after = true;
        break;
      }
    }

    if (!found_after) return false;
    if (!found_before) return after_weight > 0.0f;
    return (after_weight - before_weight) >= min_delta;
  }

  bool hebbian_approx(const std::vector<HebbianEntry>& entries,
                      const std::string& peer_id,
                      float expected,
                      float tolerance = 0.01f) {
    for (const auto& entry : entries) {
      if (entry.node_id == peer_id) {
        float diff = entry.weight - expected;
        if (diff < 0) diff = -diff;
        return diff <= tolerance;
      }
    }
    return false;
  }

  /* Parse block hash from STORE_FILE HASH response.
     Format: HASH <desc_hash_hex> <file_hash_hex> <final_byte> <stored_checksum_hex> */
  std::string parse_hash_from_store_response(const std::string& response) {
    if (response.find(CTRL_RESP_HASH) != 0) return "";
    std::istringstream stream(response.substr(strlen(CTRL_RESP_HASH) + 1));
    std::string desc_hash_hex, file_hash_hex, stored_checksum_hex;
    size_t final_byte;
    stream >> desc_hash_hex >> file_hash_hex >> final_byte >> stored_checksum_hex;
    return desc_hash_hex;
  }

  /* Parse capacity from STATUS response.
     Format: STATUS node_id=<id> peers=<n> blocks=<n> relay=<status> nat=<type> endpoint=<n> capacity=<float> */
  float parse_capacity_from_status(const std::string& response) {
    size_t pos = response.find("capacity=");
    if (pos == std::string::npos) return -1.0f;
    return strtof(response.c_str() + pos + 9, nullptr);
  }

private:
  int connect_control_socket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
        return fd;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    close(fd);
    return -1;
  }
};

/* ================================================================ */
/*  Test cases                                                       */
/* ================================================================ */

TEST_F(RpcIntegrationTest, FixtureCompiles) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  EXPECT_TRUE(true);
#endif
}

TEST_F(RpcIntegrationTest, FindBlockChain) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 3-node chain: A -> B -> C */
  auto chain = make_chain(3);
  ASSERT_EQ(chain.size(), 3u);

  /* Store a block on node C */
  std::string store_resp = send_command(chain[2].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node C: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  /* Clear event logs on all nodes */
  for (size_t idx = 0; idx < chain.size(); idx++) {
    clear_events(chain[idx].control_fd);
  }

  /* Node A searches for the block */
  std::string find_resp = send_command(chain[0].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + block_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node A: " << find_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify node B has RECEIVED FIND_BLOCK event */
  auto events_b = get_events(chain[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node B should have received FIND_BLOCK";

  /* Verify node B has FORWARDED FIND_BLOCK event */
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_FORWARDED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node B should have forwarded FIND_BLOCK";

  /* Verify node C has RECEIVED FIND_BLOCK event */
  auto events_c = get_events(chain[2].control_fd);
  EXPECT_TRUE(has_event(events_c, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node C should have received FIND_BLOCK";

  /* Verify node C has SENT FIND_BLOCK_RESPONSE event */
  EXPECT_TRUE(has_event(events_c, MSG_DIRECTION_SENT_VAL, WIRE_FIND_BLOCK_RESPONSE_VAL))
      << "Node C should have sent FIND_BLOCK_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, FindBlockTTLExpiry) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 4-node chain: A -> B -> C -> D */
  auto chain = make_chain(4);
  ASSERT_EQ(chain.size(), 4u);

  /* Clear event logs */
  for (size_t idx = 0; idx < chain.size(); idx++) {
    clear_events(chain[idx].control_fd);
  }

  /* Node A searches for a nonexistent hash */
  std::string fake_hash(64, 'a');
  std::string find_resp = send_command(chain[0].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + fake_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node A: " << find_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify that FIND_BLOCK propagated through intermediate nodes */
  auto events_b = get_events(chain[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node B should have received FIND_BLOCK";

  /* Verify that FIND_BLOCK reached the end of the chain */
  auto events_c = get_events(chain[2].control_fd);
  EXPECT_TRUE(has_event(events_c, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node C should have received FIND_BLOCK";

  /* Phase 0 churn: unfindable hash terminates as NOT_FOUND (chain of 4
     cannot exhaust TTL 6), so the origin's ring record closes. */
  ChurnCounters churn_a =
      wait_for_closed_record(chain[0].control_fd, "DN", 15);
  ASSERT_GT(churn_a.records.size(), 0u)
      << "Origin node A should record a closed ring lookup (deadline or "
         "not-found)";
  bool any_hop_forwarded = false;
  for (size_t idx = 1; idx < chain.size(); idx++) {
    ChurnCounters churn_hop = parse_churn_response(
        send_command(chain[idx].control_fd, CTRL_CHURN));
    if (churn_hop.find_hops_forwarded > 0) any_hop_forwarded = true;
  }
  EXPECT_TRUE(any_hop_forwarded)
      << "Intermediate chain nodes should count forwarded find hops";
#endif
}

TEST_F(RpcIntegrationTest, StoreBlockReplicationChain) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 3-node chain: A -> B -> C */
  auto chain = make_chain(3);
  ASSERT_EQ(chain.size(), 3u);

  /* Phase 1 §9: the origin's store record (asserted below) is only
     meaningful if the PUT actually fanned a declared remote replica out to
     the chain. Warm the A↔B ring adjacency first — the store fan-out needs
     B in A's ring above the candidate weight gate, which needs the
     ping-capacity exchange to land (same reason StoreBlockHebbianDiamond
     polls its warm-up instead of sleeping a fixed period). */
  const auto chain_warmup_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(60);
  bool chain_warmed = false;
  while (!chain_warmed && std::chrono::steady_clock::now() < chain_warmup_deadline) {
    send_command(chain[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[1].node_id);
    send_command(chain[1].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[0].node_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    chain_warmed = ring_entry_ready(send_command(chain[0].control_fd, CTRL_RING),
                                    chain[1].node_id);
  }
  EXPECT_TRUE(chain_warmed)
      << "the chain adjacency never warmed up: B never entered A's ring, "
      << "so the origin would finalize its shed with no candidate";

  /* Raise B's capacity above the 0.80 exhale threshold BEFORE the PUT: the
     fan-out store then declines at B, so the stored block stays local-only
     on A. That makes the shed's PING_BLOCK probe report NOT-found at B —
     the block enters the shed's PRESERVED set and gets a store-then-delete
     (the only origin flow that opens an aggregated churn store record; a
     found-elsewhere block is deleted directly as redundant, with no store
     record at all). */
  ASSERT_TRUE(set_node_capacity(chain[1].control_fd, 0.9f))
      << "SET_CAPACITY 0.9 on node B";

  /* Store a block on node A */
  std::string store_resp = send_command(chain[0].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node A: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  /* Clear event logs */
  for (size_t idx = 0; idx < chain.size(); idx++) {
    clear_events(chain[idx].control_fd);
  }

  /* Node B uses FIND_BLOCK to locate the block */
  std::string find_resp = send_command(chain[1].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + block_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node B: " << find_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify node B received FIND_BLOCK_RESPONSE */
  auto events_b = get_events(chain[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_RESPONSE_VAL))
      << "Node B should have received FIND_BLOCK_RESPONSE";

  /* Phase 0 churn: the origin (node B) records a completed lookup and the
     block reply bytes flow through. */
  ChurnCounters churn_b_wait =
      wait_for_closed_record(chain[1].control_fd, "F", 10);
  ASSERT_GT(churn_b_wait.records.size(), 0u)
      << "Origin node B should record a completed ring lookup";
  ASSERT_GT(churn_b_wait.block_reply_events, 0u)
      << "Origin node B should count block reply events after the found "
         "delivery";

  /* Phase 1 §9 test 1 (truthful storage): the finalized shed store reports
     its DISTINCT verified REMOTE holders. The shed's store-then-delete is
     the only flow that aggregates origin store records — PUT announces are
     fire-and-forget (reply_to == NULL, no churn record) — so drive a
     respiration exhale on the ORIGIN: the block is preserved by the
     PING_BLOCK probe (B declined the fan-out above), B is lowered back to a
     real accepting capacity, A gets its second replica peer (C) warmed into
     the ring, and the cache ceiling is shrunk below the stored content
     (capacity 1.0 → exhale). B and C both ACCEPT the shed store, their
     verified-commitment acks fill the declared FANOUT replica slots, the
     record finalizes with holders, and §1.4's gate deletes the local copy. */
  ASSERT_TRUE(set_node_capacity(chain[1].control_fd, 0.0f))
      << "SET_CAPACITY 0.0 on node B (shed store must be accepted)";

  /* Give A a second ring replica (C): with the declared FANOUT replica
     count of 3 and two hops responding, the origin's pending finalizes once
     the responses land instead of waiting on the 30s deadline sweep (whose
     window overlaps the respiration's 30s shed watchdog). */
  send_command(chain[0].control_fd,
      std::string(CTRL_ADD_PEER) + " " + chain[2].node_id + " " +
      std::to_string(chain[2].endpoint_id));
  send_command(chain[2].control_fd,
      std::string(CTRL_ADD_PEER) + " " + chain[0].node_id + " " +
      std::to_string(chain[0].endpoint_id));
  ASSERT_TRUE(wait_for_peers(chain[0].control_fd, 2))
      << "node A should peer with C";
  const auto ac_warmup_deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(60);
  bool ac_warmed = false;
  while (!ac_warmed && std::chrono::steady_clock::now() < ac_warmup_deadline) {
    send_command(chain[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[2].node_id);
    send_command(chain[2].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[0].node_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ac_warmed = ring_entry_ready(send_command(chain[0].control_fd, CTRL_RING),
                                 chain[2].node_id);
  }
  EXPECT_TRUE(ac_warmed)
      << "C never entered A's ring: the shed's second replica slot has no "
      << "candidate";

  const size_t blocks_before_shed = parse_blocks_from_status(
      send_command(chain[0].control_fd, CTRL_STATUS));
  ASSERT_GE(blocks_before_shed, 1u) << "node A must hold the stored block";
  std::string max_cap_resp = send_command(chain[0].control_fd,
      std::string(CTRL_SET_MAX_CAPACITY_BYTES) + " 128000");
  ASSERT_NE(max_cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SET_MAX_CAPACITY_BYTES on node A: " << max_cap_resp;

  ChurnCounters churn_a_store;
  std::string origin_store_record = wait_for_store_record(
      chain[0].control_fd, "CTH", 45, &churn_a_store);
  ASSERT_FALSE(origin_store_record.empty())
      << "Node A's shed store should have finalized a record (last churn: "
      << send_command(chain[0].control_fd, CTRL_CHURN) << ")";
  StoreRecord finalized;
  ASSERT_TRUE(parse_store_record(origin_store_record, finalized));
  EXPECT_GE(finalized.acks, 1u)
      << "Finalized shed store record must report >= 1 verified remote "
      << "holder: " << origin_store_record;
  /* This fixture delivers at least one remote holder, so NO store op may
     have finalized zero-acked. */
  EXPECT_EQ(churn_a_store.store_ops_zero_acks, 0u)
      << "A shed with a reachable verified holder must not count any "
         "zero-ack store op";
  /* §1.4's true branch: with a verified holder the shed deletes the local
     copy — node A's block count must drop. */
  const size_t blocks_after_shed = parse_blocks_from_status(
      send_command(chain[0].control_fd, CTRL_STATUS));
  EXPECT_LT(blocks_after_shed, blocks_before_shed)
      << "a verified remote holder should shed the origin's local copy "
      << "(blocks before=" << blocks_before_shed
      << " after=" << blocks_after_shed << "): " << origin_store_record;
#endif
}

/* Phase 1 §9 test 3 (truthful storage): a SHED whose peers decline must
   (a) finalize its origin store record with acks == 0, closing as a
   zero-ack store op (the churn zerostore counter moves), and (b) never
   delete the local copy — the Phase 1 §1.4 shed gate requires
   accepted && replicas >= 1, so a zero-remote claim keeps the origin's
   block. Topology: A peers with BOTH B and C (the store's declared
   FANOUT replica slots), and both are raised to capacity 0.9 BEFORE the
   PUT — the fan-out declines, so the block stays local-only on A, the
   PING_BLOCK probe reports NOT-found (preserved set → store-then-delete
   is issued), and both candidates decline the shed store itself. */
TEST_F(RpcIntegrationTest, StoreBlockZeroHoldersKeptLocal) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto chain = make_chain(3);
  ASSERT_EQ(chain.size(), 3u);

  /* Warm the A↔B and A↔C ring adjacencies (store fan-out needs the
     candidates above the weight gate; same warm-up as
     StoreBlockReplicationChain). With both replica peers, the shed's two
     declines close the origin's pending record immediately instead of the
     30s deadline sweep. */
  send_command(chain[0].control_fd,
      std::string(CTRL_ADD_PEER) + " " + chain[2].node_id + " " +
      std::to_string(chain[2].endpoint_id));
  send_command(chain[2].control_fd,
      std::string(CTRL_ADD_PEER) + " " + chain[0].node_id + " " +
      std::to_string(chain[0].endpoint_id));
  ASSERT_TRUE(wait_for_peers(chain[0].control_fd, 2))
      << "node A should peer with C";
  const auto chain_warmup_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(60);
  bool ac_warmed = false;
  while (!ac_warmed && std::chrono::steady_clock::now() < chain_warmup_deadline) {
    send_command(chain[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[1].node_id);
    send_command(chain[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + chain[2].node_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ac_warmed = ring_entry_ready(send_command(chain[0].control_fd, CTRL_RING),
                                 chain[1].node_id) &&
                ring_entry_ready(send_command(chain[0].control_fd, CTRL_RING),
                                 chain[2].node_id);
  }
  EXPECT_TRUE(ac_warmed)
      << "the store peer adjacency never warmed up: B/C never entered A's "
      << "ring, so the shed store could not even be attempted";

  /* Raise BOTH peers above the 0.80 exhale threshold BEFORE the PUT: the
     fan-out store declines at each of them (zero remote holders, by
     construction) while the later PING_BLOCK probe still answers. */
  for (size_t idx = 1; idx < chain.size(); idx++) {
    ASSERT_TRUE(set_node_capacity(chain[idx].control_fd, 0.9f))
        << "SET_CAPACITY 0.9 on node " << idx;
  }

  /* Put on node A: no peer accepts, so the block exists ONLY locally on A —
     the shed's PING_BLOCK probe reports NOT-found and the block enters the
     shed's PRESERVED set, which is what gets the store-then-delete issued. */
  std::string store_resp = send_command(chain[0].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node A: " << store_resp;
  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty());
  std::this_thread::sleep_for(std::chrono::seconds(2));

  const size_t blocks_before_shed = parse_blocks_from_status(
      send_command(chain[0].control_fd, CTRL_STATUS));
  ASSERT_GE(blocks_before_shed, 1u) << "node A must hold the stored block";

  /* Trigger the shed: capacity 1.0 → exhale on the origin. Both peers
     decline the store-then-delete; with 3 declared replica slots and only
     two responders the origin's deadline sweep (30s per request) is what
     finalizes the zero-ack record (reason T) — poll to 60s so the sweep +
     margin fit even under a valgrind-slowed tick. Mind the runtime: this
     single test pays the timeout sweep. */
  std::string max_cap_resp = send_command(chain[0].control_fd,
      std::string(CTRL_SET_MAX_CAPACITY_BYTES) + " 128000");
  ASSERT_NE(max_cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SET_MAX_CAPACITY_BYTES on node A: " << max_cap_resp;

  ChurnCounters churn_a;
  std::string origin_record = wait_for_store_record(
      chain[0].control_fd, "CTH", 60, &churn_a);
  ASSERT_FALSE(origin_record.empty())
      << "Node A's shed should have finalized its store record (last churn: "
      << send_command(chain[0].control_fd, CTRL_CHURN) << ")";
  StoreRecord finalized;
  ASSERT_TRUE(parse_store_record(origin_record, finalized));
  EXPECT_EQ(finalized.acks, 0u)
      << "With every peer at capacity 0.9 the finalized record must report "
         "zero verified holders: " << origin_record;

  /* The churn zerostore counter (store_ops_zero_acks) must move. */
  ASSERT_GE(churn_a.store_ops_started, 1u)
      << "the shed should have opened a store op record";
  EXPECT_GE(churn_a.store_ops_zero_acks, 1u)
      << "a zero-remote-holders shed must count as a zero-ack store op";

  /* The origin keeps its local copy: the shed gate (Phase 1 §1.4) never
     deletes on an unaccepted / zero-remote result. */
  const size_t blocks_after_shed = parse_blocks_from_status(
      send_command(chain[0].control_fd, CTRL_STATUS));
  EXPECT_EQ(blocks_after_shed, blocks_before_shed)
      << "a zero-holder shed must not delete the origin's local copy "
      << "(before=" << blocks_before_shed << " after=" << blocks_after_shed
      << "): " << origin_record;
  EXPECT_GE(blocks_after_shed, 1u)
      << "node A must still hold the block when no remote holder verified";
#endif
}

TEST_F(RpcIntegrationTest, PingRoundTrip) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 2-node mesh */
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  /* Clear event logs */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  /* Node A pings Node B */
  std::string ping_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_PING_PEER) + " " + mesh[1].node_id);
  EXPECT_NE(ping_resp.find(CTRL_RESP_OK), std::string::npos)
      << "PING_PEER from node A: " << ping_resp;

  /* Wait for ping round trip */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify Node B has RECEIVED PING event */
  auto events_b = get_events(mesh[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_VAL))
      << "Node B should have received PING";

  /* Verify Node A has RECEIVED PING_RESPONSE event */
  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_RESPONSE_VAL))
      << "Node A should have received PING_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, HebbianVerification) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 2-node mesh */
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  /* Query Hebbian weights before ping */
  auto hebbian_before_a = get_hebbian(mesh[0].control_fd);

  /* Clear event logs */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  /* Node A pings Node B multiple times */
  for (int ping_count = 0; ping_count < 3; ping_count++) {
    std::string ping_resp = send_command(mesh[0].control_fd,
        std::string(CTRL_PING_PEER) + " " + mesh[1].node_id);
    EXPECT_NE(ping_resp.find(CTRL_RESP_OK), std::string::npos)
        << "PING_PEER #" << ping_count << " from node A: " << ping_resp;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }

  /* Wait for all responses */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Query Hebbian weights after ping */
  auto hebbian_after_a = get_hebbian(mesh[0].control_fd);

  /* Verify weight toward Node B increased */
  EXPECT_TRUE(hebbian_increased(hebbian_before_a, hebbian_after_a, mesh[1].node_id))
      << "Node A's Hebbian weight toward Node B should have increased";

  /* Verify Node A has SENT PING events and RECEIVED PING_RESPONSE events */
  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_SENT_VAL, WIRE_PING_VAL), 1u)
      << "Node A should have sent at least one PING";
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_RESPONSE_VAL), 1u)
      << "Node A should have received at least one PING_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, FindBlockVisitedBloomDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create diamond topology: A-B-D, A-C-D */
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  /* Store a block on D (node 3) */
  std::string store_resp = send_command(diamond[3].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node D: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  /* Clear event logs on all nodes */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  /* Node A (node 0) searches for the block */
  std::string find_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + block_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node A: " << find_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(3));

  /* D should receive FindBlock (from B and/or C) */
  auto events_d = get_events(diamond[3].control_fd);
  EXPECT_TRUE(has_event(events_d, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL))
      << "Node D should have received FIND_BLOCK";

  /* D should NOT have FORWARDED FIND_BLOCK back to any node in the visited bloom.
   * When D receives FindBlock, the visited bloom contains at least A and
   * whichever intermediate node forwarded to D. D should not forward back to
   * those nodes. Count forwarded events from D — should be zero or minimal. */
  size_t d_forward_count = count_events(events_d, MSG_DIRECTION_FORWARDED_VAL, WIRE_FIND_BLOCK_VAL);

  /* In a diamond: A forwards to B,C. B forwards to D. C forwards to D.
   * D's visited bloom contains A and whichever of B/C forwarded to D.
   * D should not forward back to A, B, or C since they're in the bloom.
   * If D has the block, it responds directly. If D doesn't have the block
   * but all peers are in the visited bloom, D returns NOT_FOUND. */
  EXPECT_LE(d_forward_count, 1u)
      << "Node D should not forward FIND_BLOCK to visited nodes";

  /* Verify total forwarded FindBlock events are bounded (no routing loops) */
  size_t total_forwards = 0;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    total_forwards += count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_FIND_BLOCK_VAL);
  }
  /* A->B, A->C (2 forwards from A), B->D (1 forward from B), C->D (1 from C) = 4 max */
  EXPECT_LE(total_forwards, 6u)
      << "Total forwarded FIND_BLOCK messages should be bounded (no loops)";
#endif
}

/* Phase 2 §2.3: the origin's VERIFIED found result cancels the still-running
   branches on the wire. Diamond A-B-D, A-C-D with the block at D: A's find
   goes out via B and C; the found reaches the origin through ONE branch and
   A floods one WIRE_FIND_CANCEL to every connected peer. Every node that
   holds the (origin, message_id) query in its dup LRU (B, C, D) prunes its
   FIND_SERVE pendings and relays the cancel EXACTLY once (cancel marker);
   the origin itself never relays (its own find never claimed the LRU). */
TEST_F(RpcIntegrationTest, FindCancelSuppression) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create diamond topology: A-B-D, A-C-D */
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  /* Store a block on D (node 3) */
  std::string store_resp = send_command(diamond[3].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node D: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  /* Clear event logs on all nodes */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  /* Node A (node 0) searches for the block */
  std::string find_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + block_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node A: " << find_resp;

  /* The lookup must terminate as FOUND at the origin: the cancel is the
     verified-success side effect, so the record must close first. */
  bool origin_found_closed = false;
  for (int attempt = 0; attempt < 30 && !origin_found_closed; attempt++) {
    ChurnCounters churn_a = parse_churn_response(
        send_command(diamond[0].control_fd, CTRL_CHURN));
    for (const std::string& record : churn_a.records) {
      size_t reason_position = record.find(':');
      if (reason_position != std::string::npos &&
          record[reason_position + 1] == 'F') {
        origin_found_closed = true;
        break;
      }
    }
    if (!origin_found_closed) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }
  ASSERT_TRUE(origin_found_closed)
      << "Origin node A should record a closed FOUND lookup";

  /* The origin CANCELS once its result is verified: poll until A has sent
     at least one cancel (to either child). */
  bool origin_cancel_sent = false;
  for (int attempt = 0; attempt < 40 && !origin_cancel_sent; attempt++) {
    auto events_a = get_events(diamond[0].control_fd);
    origin_cancel_sent =
        has_event(events_a, MSG_DIRECTION_SENT_VAL, WIRE_FIND_CANCEL_VAL);
    if (!origin_cancel_sent) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }
  ASSERT_TRUE(origin_cancel_sent)
      << "The verified found at the origin should send a WIRE_FIND_CANCEL";

  /* Give the cancel one relay hop to reach the whole diamond. */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  auto events_a = get_events(diamond[0].control_fd);
  auto events_b = get_events(diamond[1].control_fd);
  auto events_c = get_events(diamond[2].control_fd);
  auto events_d = get_events(diamond[3].control_fd);

  /* The cancel flooded to every connected peer: B and C (each also relay
     their own copy). */
  EXPECT_GE(count_events(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 1u)
      << "Node B should have received the find cancel";
  EXPECT_GE(count_events(events_c, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 1u)
      << "Node C should have received the find cancel";
  EXPECT_GE(count_events(events_d, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 1u)
      << "Node D should have received the relayed find cancel";

  /* Relay bounds: each query-holding node relays ONCE — B and C (A's copy)
     and D (from B's or C's relay) each send at most 2 peer copies, and the
     receiving node sees at most 2 cancel deliveries (its upstream peers'
     relays; the origin never re-relays). */
  EXPECT_LE(count_events(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 2u);
  EXPECT_LE(count_events(events_c, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 2u);
  EXPECT_LE(count_events(events_d, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_CANCEL_VAL), 2u);

  /* Churn observability: ONE send at the origin, ONE relay per node that
     held the query, NO relay at the origin. */
  auto poll_counters = [&](size_t node_index, uint64_t expect_sent,
                           uint64_t expect_relayed) {
    ChurnCounters last;
    for (int attempt = 0; attempt < 40; attempt++) {
      last = parse_churn_response(
          send_command(diamond[node_index].control_fd, CTRL_CHURN));
      if (last.find_cancels_sent == expect_sent &&
          last.find_cancels_relayed == expect_relayed) {
        return last;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return last;
  };
  ChurnCounters counters_a =
      poll_counters(0, 1, 0);
  EXPECT_EQ(counters_a.find_cancels_sent, 1u)
      << "The origin cancels exactly once per verified found";
  EXPECT_EQ(counters_a.find_cancels_relayed, 0u)
      << "The origin must not relay cancels for its own lookup";
  for (size_t node_index = 1; node_index <= 3; node_index++) {
    ChurnCounters counters = poll_counters(node_index, 0, 1);
    EXPECT_EQ(counters.find_cancels_relayed, 1u)
        << "Node " << node_index << " must relay the cancel exactly once";
    EXPECT_EQ(counters.find_cancels_sent, 0u)
        << "Only the ORIGIN sends an unsolicited cancel";
  }
#endif
}

TEST_F(RpcIntegrationTest, FindBlockFullMeshVisitedBloomBound) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 4-node full mesh */
  auto mesh = make_full_mesh(4);
  ASSERT_EQ(mesh.size(), 4u);

  /* Clear event logs */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  /* Node A searches for a nonexistent hash */
  std::string fake_hash(64, 'a');
  std::string find_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_FIND_BLOCK) + " " + fake_hash);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_BLOCK from node A: " << find_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(3));

  /* Verify no node is flooded with FindBlock messages (no routing loop) */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    auto events = get_events(mesh[idx].control_fd);
    size_t recv_count = count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_BLOCK_VAL);
    /* Each node should receive at most a bounded number of FindBlock messages,
     * not an exponential explosion from routing loops */
    EXPECT_LE(recv_count, 6u)
        << "Node " << idx << " received too many FIND_BLOCK messages (possible loop)";
  }
#endif
}

TEST_F(RpcIntegrationTest, RankBlockVisitedBloomDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create diamond topology: A-B-D, A-C-D */
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  /* Clear event logs on all nodes */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  /* Node A (node 0) sends a RANK_BLOCK for a random hash */
  std::string rank_hash(64, 'b');  /* arbitrary hash */
  std::string rank_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_RANK_BLOCK) + " " + rank_hash);
  EXPECT_NE(rank_resp.find(CTRL_RESP_OK), std::string::npos)
      << "RANK_BLOCK from node A: " << rank_resp;

  /* Wait for propagation */
  std::this_thread::sleep_for(std::chrono::seconds(3));

  /* Count RANK_BLOCK forwarded events across all nodes.
   * With visited_bloom, each node should only forward to nodes not already
   * visited. In a diamond: A forwards to B,C (2 max). B forwards to D (1).
   * C forwards to D (1). D has no unvisited peers, so 0 forwards.
   * Total forwards should be bounded, not exponential. */
  size_t total_forwards = 0;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    total_forwards += count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_RANK_BLOCK_VAL);
  }
  /* Max expected: A->B, A->C, B->D, C->D = 4 forwards */
  EXPECT_LE(total_forwards, 6u)
      << "Total forwarded RANK_BLOCK messages should be bounded (no loops)";

  /* D may forward once per incoming RankBlock (one from B, one from C).
   * Each incoming message has a different visited_bloom, so D can forward
   * to the peer not yet visited in that bloom. Bounded by incoming count. */
  auto events_d = get_events(diamond[3].control_fd);
  size_t d_forward_count = count_events(events_d, MSG_DIRECTION_FORWARDED_VAL, WIRE_RANK_BLOCK_VAL);
  EXPECT_LE(d_forward_count, 2u)
      << "Node D should forward at most once per incoming RANK_BLOCK";
#endif
}

TEST_F(RpcIntegrationTest, GossipDiscoveryDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create diamond topology: A-B-D, A-C-D */
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  /* Clear event logs on all nodes */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  /* Trigger gossip on all nodes so they exchange ring membership */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    send_command(diamond[idx].control_fd, CTRL_GOSSIP);
  }

  /* Wait for gossip propagation */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify that WIRE_GOSSIP was sent by at least one node */
  bool any_gossip_sent = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_SENT_VAL, WIRE_GOSSIP_VAL) > 0) {
      any_gossip_sent = true;
      break;
    }
  }
  EXPECT_TRUE(any_gossip_sent) << "At least one node should have sent WIRE_GOSSIP";

  /* Verify that WIRE_GOSSIP was received by at least one node */
  bool any_gossip_received = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_GOSSIP_VAL) > 0) {
      any_gossip_received = true;
      break;
    }
  }
  EXPECT_TRUE(any_gossip_received) << "At least one node should have received WIRE_GOSSIP";

  /* Verify that WIRE_GOSSIP_PULL was received (PUSHPULL mode) */
  bool any_pull_received = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_GOSSIP_PULL_VAL) > 0) {
      any_pull_received = true;
      break;
    }
  }
  EXPECT_TRUE(any_pull_received) << "At least one node should have received WIRE_GOSSIP_PULL";

  /* Verify gossip traffic is bounded — no flooding.
   * In a diamond with 4 nodes each having 2 peers, each gossip tick
   * sends at most 1 WIRE_GOSSIP per connected peer target. Each
   * received WIRE_GOSSIP triggers exactly 1 WIRE_GOSSIP_PULL back.
   * Total gossip messages (GOSSIP_SENT + GOSSIP_RECEIVED + PULL_RECEIVED)
   * should be well under 40. */
  size_t total_gossip_events = 0;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    total_gossip_events += count_events(events, MSG_DIRECTION_SENT_VAL, WIRE_GOSSIP_VAL);
    total_gossip_events += count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_GOSSIP_VAL);
    total_gossip_events += count_events(events, MSG_DIRECTION_SENT_VAL, WIRE_GOSSIP_PULL_VAL);
    total_gossip_events += count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_GOSSIP_PULL_VAL);
  }
  EXPECT_LE(total_gossip_events, 40u)
      << "Total gossip traffic should be bounded, got " << total_gossip_events;

  /* Phase 0 churn: gossip traffic shows up in the background byte counters.
     Poll up to 5s in case the last gossip tick has not drained yet. */
  bool any_background_traffic = false;
  for (int poll_second = 0; poll_second < 5 && !any_background_traffic;
       poll_second++) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    for (size_t idx = 0; idx < diamond.size(); idx++) {
      ChurnCounters churn = parse_churn_response(
          send_command(diamond[idx].control_fd, CTRL_CHURN));
      if (churn.bg_tx_bytes > 0) {
        any_background_traffic = true;
        break;
      }
    }
  }
  EXPECT_TRUE(any_background_traffic)
      << "At least one diamond node should have counted background tx bytes "
         "(gossip)";
#endif
}

TEST_F(RpcIntegrationTest, ClosestNodesDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create diamond topology: A-B-D, A-C-D */
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  /* Let gossip establish ring membership first */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    send_command(diamond[idx].control_fd, CTRL_GOSSIP);
  }
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Clear event logs */
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  /* Node A initiates closest-nodes query for Node D */
  std::string closest_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_CLOSEST_NODES) + " " + diamond[3].node_id);
  EXPECT_NE(closest_resp.find(CTRL_RESP_OK), std::string::npos)
      << "CLOSEST_NODES from node A: " << closest_resp;

  /* Wait for query propagation */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Verify WIRE_CLOSEST_NODES was sent by at least one node */
  bool any_closest_sent = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_SENT_VAL, WIRE_CLOSEST_NODES_VAL) > 0 ||
        count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_CLOSEST_NODES_VAL) > 0) {
      any_closest_sent = true;
      break;
    }
  }
  EXPECT_TRUE(any_closest_sent) << "At least one node should have sent WIRE_CLOSEST_NODES";

  /* Verify WIRE_CLOSEST_NODES_RESPONSE was received */
  bool any_response_received = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_CLOSEST_NODES_RESPONSE_VAL) > 0) {
      any_response_received = true;
      break;
    }
  }
  EXPECT_TRUE(any_response_received) << "At least one node should have received WIRE_CLOSEST_NODES_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, MeasureNodesLatency) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  /* Create 2-node mesh */
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  /* Let ping/gossip establish latency cache */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    send_command(mesh[idx].control_fd, CTRL_GOSSIP);
  }
  std::this_thread::sleep_for(std::chrono::seconds(2));

  /* Clear event logs */
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  /* Node A measures latency to Node B */
  std::string measure_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_MEASURE_NODES) + " " + mesh[1].node_id);
  EXPECT_NE(measure_resp.find(CTRL_RESP_OK), std::string::npos)
      << "MEASURE_NODES from node A: " << measure_resp;

  /* Wait for response */
  std::this_thread::sleep_for(std::chrono::seconds(1));

  /* Verify WIRE_MEASURE_NODES was sent */
  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_SENT_VAL, WIRE_MEASURE_NODES_VAL), 1u)
      << "Node A should have sent WIRE_MEASURE_NODES";

  /* Verify WIRE_MEASURE_NODES_RESPONSE was received */
  bool any_measure_response = false;
  for (size_t idx = 0; idx < mesh.size(); idx++) {
    auto events = get_events(mesh[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_MEASURE_NODES_RESPONSE_VAL) > 0) {
      any_measure_response = true;
      break;
    }
  }
  EXPECT_TRUE(any_measure_response) << "At least one node should have received WIRE_MEASURE_NODES_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, PingCapacityRoundTrip) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  std::string cap_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_PING_CAPACITY) + " " + mesh[1].node_id);
  EXPECT_NE(cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "PING_CAPACITY from node A: " << cap_resp;

  std::this_thread::sleep_for(std::chrono::seconds(2));

  auto events_b = get_events(mesh[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_CAPACITY_VAL))
      << "Node B should have received PING_CAPACITY";

  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_CAPACITY_RESPONSE_VAL))
      << "Node A should have received PING_CAPACITY_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, PingCapacityHebbianVerification) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  auto hebbian_before_a = get_hebbian(mesh[0].control_fd);

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  for (int ping_count = 0; ping_count < 3; ping_count++) {
    std::string cap_resp = send_command(mesh[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + mesh[1].node_id);
    EXPECT_NE(cap_resp.find(CTRL_RESP_OK), std::string::npos)
        << "PING_CAPACITY #" << ping_count << " from node A: " << cap_resp;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }

  std::this_thread::sleep_for(std::chrono::seconds(2));

  auto hebbian_after_a = get_hebbian(mesh[0].control_fd);

  EXPECT_TRUE(hebbian_increased(hebbian_before_a, hebbian_after_a, mesh[1].node_id))
      << "Node A's Hebbian weight toward Node B should have increased after PING_CAPACITY";

  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_SENT_VAL, WIRE_PING_CAPACITY_VAL), 1u)
      << "Node A should have sent at least one PING_CAPACITY";
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_CAPACITY_RESPONSE_VAL), 1u)
      << "Node A should have received at least one PING_CAPACITY_RESPONSE";
#endif
}

TEST_F(RpcIntegrationTest, PingBlockRoundTrip) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  std::string store_resp = send_command(mesh[1].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node B: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  auto hebbian_before_a = get_hebbian(mesh[0].control_fd);

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  std::string ping_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_PING_BLOCK) + " " + mesh[1].node_id + " " + block_hash);
  EXPECT_NE(ping_resp.find(CTRL_RESP_OK), std::string::npos)
      << "PING_BLOCK from node A: " << ping_resp;

  std::this_thread::sleep_for(std::chrono::seconds(2));

  auto events_b = get_events(mesh[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_BLOCK_VAL))
      << "Node B should have received PING_BLOCK";

  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_PING_BLOCK_RESPONSE_VAL))
      << "Node A should have received PING_BLOCK_RESPONSE";

  auto hebbian_after_a = get_hebbian(mesh[0].control_fd);
  EXPECT_TRUE(hebbian_increased(hebbian_before_a, hebbian_after_a, mesh[1].node_id))
      << "Node A's Hebbian weight toward Node B should have increased after PING_BLOCK";
#endif
}

TEST_F(RpcIntegrationTest, FindNodeDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  for (size_t idx = 0; idx < diamond.size(); idx++) {
    send_command(diamond[idx].control_fd, CTRL_GOSSIP);
  }
  std::this_thread::sleep_for(std::chrono::seconds(2));

  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  std::string find_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_FIND_NODE) + " " + diamond[3].node_id);
  EXPECT_NE(find_resp.find(CTRL_RESP_OK), std::string::npos)
      << "FIND_NODE from node A: " << find_resp;

  std::this_thread::sleep_for(std::chrono::seconds(2));

  auto events_a = get_events(diamond[0].control_fd);
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_SENT_VAL, WIRE_FIND_NODE_VAL), 1u)
      << "Node A should have sent WIRE_FIND_NODE";

  bool intermediate_received = false;
  for (size_t idx = 1; idx < 3; idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (has_event(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_NODE_VAL) ||
        has_event(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_FIND_NODE_VAL)) {
      intermediate_received = true;
      break;
    }
  }
  EXPECT_TRUE(intermediate_received)
      << "At least one intermediate node should have received/forwarded FIND_NODE";

  EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_FIND_NODE_RESPONSE_VAL))
      << "Node A should have received FIND_NODE_RESPONSE";

  size_t total_forwards = 0;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    total_forwards += count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_FIND_NODE_VAL);
  }
  EXPECT_LE(total_forwards, 6u)
      << "Total forwarded FIND_NODE messages should be bounded (no loops)";
#endif
}

TEST_F(RpcIntegrationTest, SeekingBlocksRoundTrip) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  // SEEKING_BLOCKS is single-hop: sender broadcasts to all connected peers,
  // and each peer with capacity > 0 and local blocks responds directly.
  // Use a 2-node mesh where the responder has blocks and capacity > 0.
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  // Store a block on Node B
  std::string store_resp = send_command(mesh[1].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node B: " << store_resp;

  // Set capacity on Node B so network_handle_seeking_blocks doesn't bail
  // (handler returns early when local_capacity <= 0.0f)
  std::string cap_resp = send_command(mesh[1].control_fd,
      std::string(CTRL_SET_CAPACITY) + " 0.3");
  ASSERT_NE(cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SET_CAPACITY on node B: " << cap_resp;

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  // Node A broadcasts SEEKING_BLOCKS to all peers
  std::string seek_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_SEEKING_BLOCKS) + " 1.0");
  EXPECT_NE(seek_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SEEKING_BLOCKS from node A: " << seek_resp;

  std::this_thread::sleep_for(std::chrono::seconds(3));

  auto events_a = get_events(mesh[0].control_fd);
  EXPECT_GE(count_events(events_a, MSG_DIRECTION_SENT_VAL, WIRE_SEEKING_BLOCKS_VAL), 1u)
      << "Node A should have sent WIRE_SEEKING_BLOCKS";

  // Node A should receive SEEKING_BLOCKS_RESPONSE from Node B
  bool any_response = false;
  auto events_a2 = get_events(mesh[0].control_fd);
  if (count_events(events_a2, MSG_DIRECTION_RECEIVED_VAL, WIRE_SEEKING_BLOCKS_RESPONSE_VAL) > 0) {
    any_response = true;
  }
  EXPECT_TRUE(any_response) << "Node A should have received SEEKING_BLOCKS_RESPONSE from B";
#endif
}

/* OFFS-277 + relay rebind end-to-end: force one node's relay client through
 * the reconnect cycle (raw teardown + re-dial on the RETAINED configuration,
 * re-registration with a new endpoint id, WIRE_RELAY_REBIND publish +
 * server broadcast/replay, network_apply_relay_rebind cache heal) and prove
 * the recall RESPONSE leg still arrives on the healed path. */
TEST_F(RpcIntegrationTest, RecallRoundtripAfterRelayReconnect) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  std::string store_resp = send_command(mesh[1].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node B: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  /* Force node A's relay client through a reconnect cycle. */
  std::string rec_resp = send_command(mesh[0].control_fd, CTRL_RELAY_RECONNECT);
  EXPECT_NE(rec_resp.find(CTRL_RESP_OK), std::string::npos)
      << "RELAY_RECONNECT on node A: " << rec_resp;

  /* Wait until A re-registered (a NEW endpoint id from the reconnect). */
  uint32_t endpoint_before = mesh[0].endpoint_id;
  ASSERT_NE(endpoint_before, 0u);
  uint32_t endpoint_after = 0;
  bool reregistered = false;
  for (int attempt = 0; attempt < 90; attempt++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::string status = send_command(mesh[0].control_fd, CTRL_STATUS);
    endpoint_after = parse_endpoint_from_status(status);
    if (endpoint_after != 0 && endpoint_after != endpoint_before) {
      reregistered = true;
      break;
    }
  }
  ASSERT_TRUE(reregistered)
      << "Node A did not re-register after forced reconnect (endpoint "
      << endpoint_before << " unchanged); reconnect chain is broken";

  /* Give the rebind broadcast + replay a beat to land. */
  std::this_thread::sleep_for(std::chrono::seconds(2));

  clear_events(mesh[0].control_fd);
  clear_events(mesh[1].control_fd);

  std::string recall_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_RECALL_BLOCK) + " " + block_hash);
  EXPECT_NE(recall_resp.find(CTRL_RESP_OK), std::string::npos)
      << "RECALL_BLOCK from node A on healed path: " << recall_resp;

  std::this_thread::sleep_for(std::chrono::seconds(3));

  auto events_b = get_events(mesh[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_BLOCK_VAL))
      << "Node B should have received RECALL_BLOCK on the healed path";

  bool recall_responded = has_event(events_b, MSG_DIRECTION_SENT_VAL, WIRE_RECALL_ACCEPT_VAL) ||
                          has_event(events_b, MSG_DIRECTION_SENT_VAL, WIRE_RECALL_DECLINE_VAL);
  EXPECT_TRUE(recall_responded)
      << "Node B should have sent RECALL_ACCEPT or RECALL_DECLINE on the healed path";

  auto events_a = get_events(mesh[0].control_fd);
  bool received_recall_response = has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_ACCEPT_VAL) ||
                                   has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_DECLINE_VAL);
  EXPECT_TRUE(received_recall_response)
      << "Node A should have received the recall response on the healed path";
#endif
}

TEST_F(RpcIntegrationTest, RecallBlockRoundTrip) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  std::string store_resp = send_command(mesh[1].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node B: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash from: " << store_resp;

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  std::string recall_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_RECALL_BLOCK) + " " + block_hash);
  EXPECT_NE(recall_resp.find(CTRL_RESP_OK), std::string::npos)
      << "RECALL_BLOCK from node A: " << recall_resp;

  std::this_thread::sleep_for(std::chrono::seconds(3));

  auto events_b = get_events(mesh[1].control_fd);
  EXPECT_TRUE(has_event(events_b, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_BLOCK_VAL))
      << "Node B should have received RECALL_BLOCK";

  bool recall_responded = has_event(events_b, MSG_DIRECTION_SENT_VAL, WIRE_RECALL_ACCEPT_VAL) ||
                          has_event(events_b, MSG_DIRECTION_SENT_VAL, WIRE_RECALL_DECLINE_VAL);
  EXPECT_TRUE(recall_responded)
      << "Node B should have sent RECALL_ACCEPT or RECALL_DECLINE";

  auto events_a = get_events(mesh[0].control_fd);
  bool received_recall_response = has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_ACCEPT_VAL) ||
                                   has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RECALL_DECLINE_VAL);
  EXPECT_TRUE(received_recall_response)
      << "Node A should have received RECALL_ACCEPT or RECALL_DECLINE";
#endif
}

TEST_F(RpcIntegrationTest, StoreBlockHebbianDiamond) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto diamond = make_diamond();
  ASSERT_EQ(diamond.size(), 4u);

  // Warm up before the store: PingCapacity is sent automatically on connect,
  // but the responses need time to land, the salutation has to insert the
  // peers into the rings, and the ring nodes' hebbian weight has to clear
  // the gates store_block_execute reads (next-hop candidates come from the
  // rings; a below-MIN_WEIGHT peer is skipped). Fixed 1 s sleeps flaked:
  // under load a round's responses can still be in flight when all rounds
  // have "run". Poll instead — ring-membership per adjacency (the net_node
  // entry carries w_{self→peer}, the exact gate input) with a bounded
  // deadline.
  // Diamond: A↔B, A↔C, B↔D, C↔D
  const auto warmup_deadline = std::chrono::steady_clock::now() +
                               std::chrono::seconds(60);
  bool warmed_up = false;
  while (!warmed_up && std::chrono::steady_clock::now() < warmup_deadline) {
    send_command(diamond[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + diamond[1].node_id);
    send_command(diamond[0].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + diamond[2].node_id);
    send_command(diamond[1].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + diamond[3].node_id);
    send_command(diamond[2].control_fd,
        std::string(CTRL_PING_CAPACITY) + " " + diamond[3].node_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    warmed_up =
        ring_entry_ready(send_command(diamond[0].control_fd, CTRL_RING),
                         diamond[1].node_id) &&
        ring_entry_ready(send_command(diamond[0].control_fd, CTRL_RING),
                         diamond[2].node_id) &&
        ring_entry_ready(send_command(diamond[1].control_fd, CTRL_RING),
                         diamond[3].node_id) &&
        ring_entry_ready(send_command(diamond[2].control_fd, CTRL_RING),
                         diamond[3].node_id);
  }
  EXPECT_TRUE(warmed_up)
      << "the diamond adjacency never warmed up: peers never entered the "
      << "rings, or their weights never cleared FIND_BLOCK_MIN_WEIGHT "
      << "(salutation may not engage for relay-dialed peers — see OFFS-238)";

  // Store a block on Node A so it can announce it
  std::string store_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_STORE_FILE) + " 100000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE on node A: " << store_resp;

  std::string block_hash = parse_hash_from_store_response(store_resp);
  ASSERT_FALSE(block_hash.empty()) << "Failed to parse block hash";

  // Set Node A's capacity above 0.80 so store_block_should_accept returns false,
  // causing store_block_execute to enter the forwarding paths (STORE_BLOCK_FORWARDING)
  // instead of accepting locally and returning STORE_BLOCK_ACCEPTED with 0 next_hops.
  std::string cap_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_SET_CAPACITY) + " 0.9");
  ASSERT_NE(cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SET_CAPACITY on node A: " << cap_resp;

  auto hebbian_before_a = get_hebbian(diamond[0].control_fd);
  auto hebbian_before_b = get_hebbian(diamond[1].control_fd);
  auto hebbian_before_c = get_hebbian(diamond[2].control_fd);

  for (size_t idx = 0; idx < diamond.size(); idx++) {
    clear_events(diamond[idx].control_fd);
  }

  // Node A announces the locally-stored block. With capacity=0.9, it declines
  // local storage and forwards to B and C (the diamond routing).
  std::string sb_resp = send_command(diamond[0].control_fd,
      std::string(CTRL_STORE_BLOCK) + " " + block_hash + " 0");
  EXPECT_NE(sb_resp.find(CTRL_RESP_OK), std::string::npos)
      << "STORE_BLOCK from node A: " << sb_resp;

  std::this_thread::sleep_for(std::chrono::seconds(3));

  // Node A should have sent (or forwarded) STORE_BLOCK wire messages
  bool any_sent = false;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_STORE_BLOCK_VAL) > 0 ||
        count_events(events, MSG_DIRECTION_SENT_VAL, WIRE_STORE_BLOCK_VAL) > 0) {
      any_sent = true;
      break;
    }
  }
  EXPECT_TRUE(any_sent) << "STORE_BLOCK should have been sent/forwarded through the diamond";

  // Nodes B and C should have received STORE_BLOCK (they connect directly to A)
  bool intermediate_received = false;
  for (size_t idx = 1; idx <= 2; idx++) {
    auto events = get_events(diamond[idx].control_fd);
    if (has_event(events, MSG_DIRECTION_RECEIVED_VAL, WIRE_STORE_BLOCK_VAL)) {
      intermediate_received = true;
      break;
    }
  }
  EXPECT_TRUE(intermediate_received)
      << "At least one intermediate node (B or C) should have received STORE_BLOCK";

  // Node A should receive STORE_BLOCK_RESPONSE(accepted=1) from accepting peers
  auto events_a = get_events(diamond[0].control_fd);
  EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_STORE_BLOCK_RESPONSE_VAL))
      << "Node A should have received STORE_BLOCK_RESPONSE";

  // Hebbian weight should increase toward at least one peer after
  // receiving an accepted STORE_BLOCK_RESPONSE (polled below, Phase 1 §1.3
  // defers the learning to the CACHE_PUT_RESULT callback).

  // Intermediate nodes B and C should strengthen Hebbian weight toward A
  // (the predecessor that sent the STORE_BLOCK) on acceptance.
  // Poll with a bounded deadline: Phase 1 §1.3 defers both the accept reply
  // AND the accept-side Hebbian strengthen to the CACHE_PUT_RESULT callback,
  // so under relay/control latency the strengthen can land several seconds
  // after the STORE_BLOCK (the same reason the warm-up above polls instead
  // of sleeping a fixed 1s). Fixed 3s sleeps flaked here (the boost landed
  // between the event check and the first hebbian read).
  auto wait_for_hebbian_increase = [&](int control_fd,
                                       const std::vector<HebbianEntry>& before,
                                       const std::string& peer_id) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(20);
    bool increased = false;
    while (!increased && std::chrono::steady_clock::now() < deadline) {
      auto snapshot = get_hebbian(control_fd);
      if (hebbian_increased(before, snapshot, peer_id)) {
        increased = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return increased;
  };
  {
    // Node A: the accept responses travel the deferred-ack path too, so the
    // origin's hebbian_apply_success can land after the fixed 3s window.
    bool hebbian_increased_for_any_peer = false;
    const auto a_deadline = std::chrono::steady_clock::now() +
                            std::chrono::seconds(20);
    while (!hebbian_increased_for_any_peer &&
           std::chrono::steady_clock::now() < a_deadline) {
      auto hebbian_after_a = get_hebbian(diamond[0].control_fd);
      for (size_t idx = 1; idx < diamond.size(); idx++) {
        if (hebbian_increased(hebbian_before_a, hebbian_after_a,
                              diamond[idx].node_id)) {
          hebbian_increased_for_any_peer = true;
          break;
        }
      }
      if (!hebbian_increased_for_any_peer) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
    }
    EXPECT_TRUE(hebbian_increased_for_any_peer)
        << "Node A's Hebbian weight toward at least one peer should have increased after STORE_BLOCK";
  }
  EXPECT_TRUE(wait_for_hebbian_increase(diamond[1].control_fd,
                                        hebbian_before_b, diamond[0].node_id))
      << "Node B's Hebbian weight toward A should have increased after accepting STORE_BLOCK";
  EXPECT_TRUE(wait_for_hebbian_increase(diamond[2].control_fd,
                                        hebbian_before_c, diamond[0].node_id))
      << "Node C's Hebbian weight toward A should have increased after accepting STORE_BLOCK";

  // Verify forwarding is bounded (no loops via visited bloom filter)
  size_t total_forwards = 0;
  for (size_t idx = 0; idx < diamond.size(); idx++) {
    auto events = get_events(diamond[idx].control_fd);
    total_forwards += count_events(events, MSG_DIRECTION_FORWARDED_VAL, WIRE_STORE_BLOCK_VAL);
  }
  EXPECT_LE(total_forwards, 6u)
      << "Total forwarded STORE_BLOCK messages should be bounded (no loops)";
#endif
}

TEST_F(RpcIntegrationTest, RateLimitedBackoff) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  for (size_t idx = 0; idx < mesh.size(); idx++) {
    clear_events(mesh[idx].control_fd);
  }

  for (int ping_count = 0; ping_count < 30; ping_count++) {
    send_command(mesh[0].control_fd,
        std::string(CTRL_PING_PEER) + " " + mesh[1].node_id);
  }

  std::this_thread::sleep_for(std::chrono::seconds(3));

  auto events_a = get_events(mesh[0].control_fd);
  auto events_b = get_events(mesh[1].control_fd);

  bool rate_limited = has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RATE_LIMITED_VAL) ||
                      has_event(events_b, MSG_DIRECTION_SENT_VAL, WIRE_RATE_LIMITED_VAL);

  if (rate_limited) {
    EXPECT_TRUE(has_event(events_a, MSG_DIRECTION_RECEIVED_VAL, WIRE_RATE_LIMITED_VAL))
        << "Node A should have received RATE_LIMITED when rate limit is exceeded";
  }
#endif
}

TEST_F(RpcIntegrationTest, BlockCapacityTracking) {
#ifndef HAS_MSQUIC
  GTEST_SKIP() << "msquic not available";
#else
  auto mesh = make_full_mesh(2);
  ASSERT_EQ(mesh.size(), 2u);

  // Set max capacity to 10 * standard block size = 1,280,000 bytes
  // This enables block cache capacity tracking
  std::string max_cap_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_SET_MAX_CAPACITY_BYTES) + " 1280000");
  ASSERT_NE(max_cap_resp.find(CTRL_RESP_OK), std::string::npos)
      << "SET_MAX_CAPACITY_BYTES on node A: " << max_cap_resp;

  // Verify initial capacity is 0.0 (no blocks stored yet)
  std::string status_before = send_command(mesh[0].control_fd, CTRL_STATUS);
  float capacity_before = parse_capacity_from_status(status_before);
  EXPECT_NEAR(capacity_before, 0.0f, 0.01f)
      << "Capacity should be 0 before storing blocks: " << status_before;

  // Store a file on Node A — this creates multiple standard blocks
  std::string store_resp = send_command(mesh[0].control_fd,
      std::string(CTRL_STORE_FILE) + " 128000 2 3");
  ASSERT_NE(store_resp.find(CTRL_RESP_HASH), std::string::npos)
      << "STORE_FILE on node A: " << store_resp;

  // After storing, capacity should be > 0 (each block is 128000 bytes)
  std::string status_after = send_command(mesh[0].control_fd, CTRL_STATUS);
  float capacity_after = parse_capacity_from_status(status_after);
  EXPECT_GT(capacity_after, 0.0f)
      << "Capacity should be > 0 after storing blocks: " << status_after;

  // Verify capacity is proportional to block count
  // capacity = (block_count * 128000) / 1280000
  size_t blocks_pos = status_after.find("blocks=");
  ASSERT_NE(blocks_pos, std::string::npos) << "STATUS missing blocks=";
  size_t blocks_end = status_after.find(' ', blocks_pos);
  std::string blocks_str = status_after.substr(blocks_pos + 7, blocks_end - blocks_pos - 7);
  size_t block_count = std::stoul(blocks_str);
  float expected_capacity = (float)(block_count * 128000) / 1280000.0f;
  if (expected_capacity > 1.0f) expected_capacity = 1.0f;
  EXPECT_NEAR(capacity_after, expected_capacity, 0.05f)
      << "Capacity should match (blocks * 128000 / 1280000): " << status_after;

  // Node B should still have capacity 0.0 (no max_capacity_bytes set, tracking disabled)
  std::string status_b = send_command(mesh[1].control_fd, CTRL_STATUS);
  float capacity_b = parse_capacity_from_status(status_b);
  EXPECT_NEAR(capacity_b, 0.0f, 0.01f)
      << "Node B capacity should stay 0 (tracking disabled): " << status_b;
#endif
}

int main(int argc, char* argv[]) {
  for (int idx = 1; idx < argc; idx++) {
    std::string arg(argv[idx]);
    if (arg == "--mode=node" || arg == "--mode node") {
      return node_main(argc, argv);
    }
  }
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}