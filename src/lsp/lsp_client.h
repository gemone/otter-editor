// One language server: handshake, document sync, request/response pairing,
// notification dispatch. All methods run on the UI thread; the transport
// owns the reader thread.

#pragma once

#include "lsp/json_rpc.h"
#include "lsp/transport.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace otter::log {
class Logger;
}

namespace otter::lsp {

struct ServerCapabilities {
  bool completion = false;
  bool hover = false;
  bool definition = false;
  bool references = false;
  bool rename = false;
  bool formatting = false;
  bool formatting_range = false;
  bool code_action = false;
  bool signature_help = false;
  // Characters that re-trigger signature help while typing (the provider's
  // triggerCharacters; empty when the server advertised none).
  std::vector<std::string> signature_triggers;
  bool diagnostic_push = true;
  bool diagnostic_pull = false;
};

class LspClient {
  static const otter::log::Logger log_;

public:
  enum class State {
    uninitialized,
    initializing,
    initialized,
    shutting_down,
    stopped,
    crashed,
  };

  explicit LspClient(std::unique_ptr<Transport> transport);
  ~LspClient();

  LspClient(const LspClient &) = delete;
  LspClient &operator=(const LspClient &) = delete;

  bool start(const std::string &command, std::vector<std::string> args,
             const std::string &cwd, const std::string &root_uri,
             const std::string &language_id);

  void did_open(const std::string &uri, const std::string &text);
  void did_change(const std::string &uri, const std::string &text);
  void did_close(const std::string &uri);

  void tick();
  void shutdown();

  State state() const { return state_; }
  bool crashed() const { return state_ == State::crashed; }
  const ServerCapabilities &capabilities() const { return capabilities_; }
  const std::string &language_id() const { return language_id_; }

  using Diagnostics_handler =
      std::function<void(const std::string &uri, const nlohmann::json &params)>;
  void set_diagnostics_handler(Diagnostics_handler handler) {
    diagnostics_handler_ = std::move(handler);
  }

  using Response_handler = std::function<void(const nlohmann::json &)>;
  // 0 means the request never left (not started, crashed, or transport
  // failure); the handler is called with an empty json on that path too.
  std::uint64_t
  request(std::string method, nlohmann::json params, Response_handler handler,
          std::chrono::milliseconds timeout = std::chrono::seconds(10));
  void cancel(std::uint64_t id);
  void mark_crashed();

private:
  void handle_message(const JsonRpcMessage &message);
  void handle_response(const JsonRpcMessage &message);
  void handle_notification(const JsonRpcMessage &message);
  void send_notification(std::string method, nlohmann::json params);
  // Returns false after logging backpressure or marking the transport
  // crashed; callers only handle their own aftermath.
  bool send_json(const nlohmann::json &message, std::string_view what);
  // didOpen/didChange/didClose can arrive before the initialize response;
  // queue them and flush in order once the server is ready.
  void send_document_notification(std::string method, nlohmann::json params);
  void fail_pending();

  struct Queued_notification {
    std::string method;
    nlohmann::json params;
  };

  std::unique_ptr<Transport> transport_;
  State state_ = State::uninitialized;
  ServerCapabilities capabilities_;
  std::string language_id_;
  std::uint64_t next_id_ = 1;

  struct Pending_request {
    std::string method;
    Response_handler handler;
    std::chrono::steady_clock::time_point deadline;
  };
  std::unordered_map<std::uint64_t, Pending_request> pending_;
  std::unordered_map<std::string, std::uint64_t> versions_;
  std::vector<Queued_notification> queued_;
  Diagnostics_handler diagnostics_handler_;
};

} // namespace otter::lsp
