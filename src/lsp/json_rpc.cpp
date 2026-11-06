#include "lsp/json_rpc.h"

#include <cctype>
#include <charconv>

namespace otter::lsp {

namespace {

constexpr std::size_t kMaxHeaderBytes = 64 * 1024;
constexpr std::size_t kMaxPayloadBytes = 64 * 1024 * 1024;

bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb))
      return false;
  }
  return true;
}

std::string_view trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    text.remove_suffix(1);
  return text;
}

} // namespace

std::string encode_frame(std::string_view payload) {
  std::string out;
  out.reserve(payload.size() + 32);
  out += "Content-Length: ";
  out += std::to_string(payload.size());
  out += "\r\n\r\n";
  out.append(payload.data(), payload.size());
  return out;
}

void FrameDecoder::reset() {
  buffer_.clear();
  expected_length_ = 0;
  header_complete_ = false;
}

std::vector<std::string> FrameDecoder::feed(std::string_view bytes) {
  buffer_.append(bytes);
  std::vector<std::string> out;

  for (;;) {
    if (!header_complete_) {
      const std::size_t header_end = buffer_.find("\r\n\r\n");
      if (header_end == std::string::npos) {
        // A header that never ends is garbage, not a slow sender.
        if (buffer_.size() > kMaxHeaderBytes)
          reset();
        break;
      }
      const std::string_view header(buffer_.data(), header_end);
      bool have_length = false;
      std::size_t length = 0;
      std::size_t line_start = 0;
      while (line_start < header.size()) {
        const std::size_t line_end = header.find("\r\n", line_start);
        const std::string_view line =
            header.substr(line_start, line_end == std::string_view::npos
                                          ? std::string_view::npos
                                          : line_end - line_start);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos &&
            iequals(trim(line.substr(0, colon)), "Content-Length")) {
          const std::string_view value = trim(line.substr(colon + 1));
          std::size_t parsed = 0;
          const auto result = std::from_chars(
              value.data(), value.data() + value.size(), parsed);
          if (result.ec == std::errc{} &&
              result.ptr == value.data() + value.size()) {
            have_length = true;
            length = parsed;
          }
        }
        if (line_end == std::string_view::npos)
          break;
        line_start = line_end + 2;
      }
      if (!have_length || length > kMaxPayloadBytes) {
        reset();
        break;
      }
      buffer_.erase(0, header_end + 4);
      expected_length_ = length;
      header_complete_ = true;
    }

    if (buffer_.size() < expected_length_)
      break;
    out.emplace_back(buffer_.data(), expected_length_);
    buffer_.erase(0, expected_length_);
    expected_length_ = 0;
    header_complete_ = false;
  }

  return out;
}

std::optional<JsonRpcMessage> parse_message(std::string_view payload) {
  nlohmann::json json = nlohmann::json::parse(
      payload.begin(), payload.end(), nullptr, /*allow_exceptions=*/false);
  if (json.is_discarded() || !json.is_object())
    return std::nullopt;

  JsonRpcMessage msg;
  const auto version = json.find("jsonrpc");
  if (version == json.end() || !version->is_string() ||
      version->get<std::string>() != "2.0")
    return msg; // kind stays invalid

  const auto id = json.find("id");
  const auto method = json.find("method");
  const bool has_id = id != json.end() && id->is_number_integer();
  const bool has_method = method != json.end() && method->is_string();

  if (has_method && has_id) {
    msg.kind = JsonRpcMessage::Kind::request;
    msg.id = id->get<std::uint64_t>();
    msg.method = method->get<std::string>();
  } else if (has_method) {
    msg.kind = JsonRpcMessage::Kind::notification;
    msg.method = method->get<std::string>();
  } else if (has_id) {
    msg.kind = JsonRpcMessage::Kind::response;
    msg.id = id->get<std::uint64_t>();
  } else {
    return msg; // valid JSON-RPC object but matches no message shape
  }

  const auto params = json.find("params");
  if (params != json.end())
    msg.params = *params;
  const auto result = json.find("result");
  if (result != json.end()) {
    msg.has_result = true;
    msg.result = *result;
  }
  const auto error = json.find("error");
  if (error != json.end() && error->is_object()) {
    msg.has_error = true;
    const int code =
        error->value("code", static_cast<int>(ErrorCode::InternalError));
    switch (code) {
    case -32700:
      msg.error_code = ErrorCode::ParseError;
      break;
    case -32600:
      msg.error_code = ErrorCode::InvalidRequest;
      break;
    case -32601:
      msg.error_code = ErrorCode::MethodNotFound;
      break;
    case -32602:
      msg.error_code = ErrorCode::InvalidParams;
      break;
    case -32800:
      msg.error_code = ErrorCode::RequestCancelled;
      break;
    case -32801:
      msg.error_code = ErrorCode::ContentModified;
      break;
    default:
      msg.error_code = ErrorCode::InternalError;
      break;
    }
    msg.error_message = error->value("message", std::string{});
    if (const auto data = error->find("data"); data != error->end())
      msg.error_data = *data;
  }
  return msg;
}

} // namespace otter::lsp
