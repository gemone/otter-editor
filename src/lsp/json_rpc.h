// JSON-RPC 2.0 message model and LSP base-protocol framing
// (Content-Length headers, see the LSP specification "Base Protocol").

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace otter::lsp {

enum class ErrorCode : int {
  ParseError = -32700,
  InvalidRequest = -32600,
  MethodNotFound = -32601,
  InvalidParams = -32602,
  InternalError = -32603,
  RequestCancelled = -32800,
  ContentModified = -32801,
};

struct JsonRpcMessage {
  enum class Kind {
    request,
    response,
    notification,
    invalid
  } kind = Kind::invalid;
  std::uint64_t id = 0; // request / response
  std::string method;   // request / notification
  nlohmann::json params = nlohmann::json::object();
  nlohmann::json result;
  bool has_result = false;
  bool has_error = false;
  ErrorCode error_code = ErrorCode::InternalError;
  std::string error_message;
  nlohmann::json error_data;
};

// Content-Length: N\r\n\r\n{payload}
std::string encode_frame(std::string_view payload);

// Incremental decoder: feed arbitrary byte chunks, get whole payloads back.
class FrameDecoder {
public:
  std::vector<std::string> feed(std::string_view bytes);

private:
  void reset();

  std::string buffer_;
  std::size_t expected_length_ = 0;
  bool header_complete_ = false;
};

// Nullopt when the payload is not JSON at all; Kind::invalid when it is
// JSON but not a well-formed JSON-RPC 2.0 message.
std::optional<JsonRpcMessage> parse_message(std::string_view payload);

} // namespace otter::lsp
