// LSP foundation: UTF-16 positions, JSON-RPC framing/messages, file URIs.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "lsp/completion.h"
#include "lsp/diagnostic_store.h"
#include "lsp/features.h"
#include "lsp/json_rpc.h"
#include "lsp/lsp_client.h"
#include "lsp/lsp_manager.h"
#include "lsp/position.h"
#include "lsp/transport.h"
#include "platform/config.h"
#include "platform/uri.h"

#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using otter::document::Document;
using otter::lsp::encode_frame;
using otter::lsp::ErrorCode;
using otter::lsp::FrameDecoder;
using otter::lsp::from_lsp_position;
using otter::lsp::JsonRpcMessage;
using otter::lsp::parse_message;
using otter::lsp::Position;
using otter::lsp::to_lsp_position;

TEST_CASE("positions count UTF-16 code units") {
  Document doc;
  doc.insert(0, "hello");
  CHECK(to_lsp_position(doc, 0) == Position{0, 0});
  CHECK(to_lsp_position(doc, 3) == Position{0, 3});
  CHECK(to_lsp_position(doc, 5) == Position{0, 5});
  CHECK(to_lsp_position(doc, 99) == Position{0, 5}); // clamped to EOF

  Document wide;
  wide.insert(0, "abc\n你好😀x");
  CHECK(to_lsp_position(wide, 0) == Position{0, 0});
  CHECK(to_lsp_position(wide, 4) == Position{1, 0});  // after the newline
  CHECK(to_lsp_position(wide, 7) == Position{1, 1});  // after 你
  CHECK(to_lsp_position(wide, 10) == Position{1, 2}); // after 好
  CHECK(to_lsp_position(wide, 14) == Position{1, 4}); // after 😀 (2 units)
  CHECK(to_lsp_position(wide, 15) == Position{1, 5}); // after x

  // Inside a multi-byte code point: clamp to its start.
  CHECK(to_lsp_position(wide, 5) == Position{1, 0});
  CHECK(to_lsp_position(wide, 12) == Position{1, 2}); // inside the emoji

  CHECK(from_lsp_position(wide, {1, 0}) == 4);
  CHECK(from_lsp_position(wide, {1, 1}) == 7);
  CHECK(from_lsp_position(wide, {1, 2}) == 10);
  CHECK(from_lsp_position(wide, {1, 4}) == 14);
  CHECK(from_lsp_position(wide, {1, 5}) == 15);
  CHECK(from_lsp_position(wide, {1, 99}) == 15); // past line end
  CHECK(from_lsp_position(wide, {1, 3}) == 10);  // inside the surrogate pair
  CHECK(from_lsp_position(wide, {99, 0}) == 4);  // line clamp

  for (const std::size_t offset :
       {std::size_t{0}, std::size_t{4}, std::size_t{7}, std::size_t{10},
        std::size_t{14}, std::size_t{15}})
    CHECK(from_lsp_position(wide, to_lsp_position(wide, offset)) == offset);
}

TEST_CASE("JSON-RPC framing") {
  CHECK(encode_frame("abc") == "Content-Length: 3\r\n\r\nabc");
  CHECK(encode_frame("") == "Content-Length: 0\r\n\r\n");

  const std::string stream = encode_frame("{\"a\":1}") + encode_frame("[]");
  FrameDecoder decoder;
  auto frames = decoder.feed(stream);
  REQUIRE(frames.size() == 2);
  CHECK(frames[0] == "{\"a\":1}");
  CHECK(frames[1] == "[]");

  // One byte at a time still yields both frames.
  FrameDecoder split;
  std::vector<std::string> got;
  for (const char c : stream) {
    const std::string one(1, c);
    for (auto &frame : split.feed(one))
      got.push_back(std::move(frame));
  }
  REQUIRE(got.size() == 2);
  CHECK(got[0] == "{\"a\":1}");
  CHECK(got[1] == "[]");

  // A header without Content-Length is discarded without wedging.
  FrameDecoder bad;
  CHECK(bad.feed("Content-Type: x\r\n\r\njunk").empty());
  auto recovered = bad.feed(encode_frame("ok"));
  REQUIRE(recovered.size() == 1);
  CHECK(recovered[0] == "ok");
}

TEST_CASE("JSON-RPC message kinds") {
  auto request = parse_message(
      R"({"jsonrpc":"2.0","id":7,"method":"textDocument/hover","params":{"x":1}})");
  REQUIRE(request.has_value());
  CHECK(request->kind == JsonRpcMessage::Kind::request);
  CHECK(request->id == 7);
  CHECK(request->method == "textDocument/hover");
  CHECK(request->params["x"] == 1);

  auto response =
      parse_message(R"({"jsonrpc":"2.0","id":9,"result":{"ok":true}})");
  REQUIRE(response.has_value());
  CHECK(response->kind == JsonRpcMessage::Kind::response);
  CHECK(response->has_result);
  CHECK(response->result["ok"] == true);

  auto notification = parse_message(
      R"({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics","params":{}})");
  REQUIRE(notification.has_value());
  CHECK(notification->kind == JsonRpcMessage::Kind::notification);
  CHECK(notification->method == "textDocument/publishDiagnostics");

  auto error = parse_message(
      R"({"jsonrpc":"2.0","id":3,"error":{"code":-32800,"message":"cancelled"}})");
  REQUIRE(error.has_value());
  CHECK(error->kind == JsonRpcMessage::Kind::response);
  CHECK(error->has_error);
  CHECK(error->error_code == ErrorCode::RequestCancelled);
  CHECK(error->error_message == "cancelled");

  CHECK_FALSE(parse_message("not json").has_value());
  auto invalid_version = parse_message(R"({"jsonrpc":"1.0","method":"x"})");
  REQUIRE(invalid_version.has_value());
  CHECK(invalid_version->kind == JsonRpcMessage::Kind::invalid);
}

namespace {

class FakeTransport : public otter::lsp::Transport {
public:
  bool start(const std::string &, const std::vector<std::string> &args,
             const std::string &) override {
    started = true;
    start_args = args;
    return start_ok;
  }
  void stop() override { stopped = true; }
  bool send(std::string_view payload) override {
    if (!alive_ || !send_ok)
      return false;
    sent.push_back(otter::lsp::encode_frame(payload));
    return true;
  }
  std::vector<std::string> poll() override {
    std::vector<std::string> out;
    while (!incoming.empty()) {
      out.push_back(std::move(incoming.front()));
      incoming.pop_front();
    }
    return out;
  }
  bool alive() const override { return alive_; }
  int exit_code() const override { return 0; }

  void push(std::string payload) { incoming.push_back(std::move(payload)); }

  std::vector<std::string> sent;
  std::deque<std::string> incoming;
  std::vector<std::string> start_args; // the launch list LspManager passed
  bool started = false;
  bool stopped = false;
  bool start_ok = true;
  bool alive_ = true;
  bool send_ok = true; // simulates a full pipe while the child is healthy
};

std::string frame_payload(const std::string &frame) {
  const std::size_t body = frame.find("\r\n\r\n");
  if (body == std::string::npos)
    return {};
  return frame.substr(body + 4);
}

} // namespace

TEST_CASE("snippet syntax becomes plain text") {
  using otter::lsp::snippet_to_plain;
  CHECK(snippet_to_plain("plain") == "plain");
  CHECK(snippet_to_plain("foo($1)") == "foo()");
  CHECK(snippet_to_plain("${1:name}") == "name");
  CHECK(snippet_to_plain("${1|alpha,beta|}") == "alpha");
  CHECK(snippet_to_plain("${1}") == "");
  CHECK(snippet_to_plain("\\$5") == "$5");
  CHECK(snippet_to_plain("x${2:${3:inner}}y") == "xinnery");
  CHECK(snippet_to_plain("cost=$") == "cost=$");
}

TEST_CASE("completion response shapes") {
  auto items = otter::lsp::parse_completion_items(nlohmann::json::parse(R"j([
    {"label":"x","kind":5,"detail":"int","insertText":"x_val"},
    {"label":"f","insertText":{"kind":"plaintext","value":"f()"}},
    {"label":"s","insertTextFormat":2,"insertText":"foo(${1:arg})"},
    {"label":"plain"}
  ])j"));
  REQUIRE(items.size() == 4);
  CHECK(items[0].label == "x");
  CHECK(items[0].detail == "int");
  CHECK(items[0].insert_text == "x_val");
  CHECK(items[1].insert_text == "f()");
  CHECK(items[2].insert_text == "foo(arg)");
  CHECK(items[3].insert_text == "plain");

  auto list = otter::lsp::parse_completion_items(nlohmann::json::parse(
      R"({"isIncomplete":false,"items":[{"label":"only"}]})"));
  REQUIRE(list.size() == 1);
  CHECK(list[0].insert_text == "only");
  CHECK(otter::lsp::parse_completion_items(nlohmann::json()).empty());
}

TEST_CASE("definition and hover response shapes") {
  std::string uri;
  otter::lsp::Position start;
  otter::lsp::Position end;
  auto location = nlohmann::json::parse(
      R"([{"uri":"file:///a.cpp","range":{"start":{"line":3,"character":2},"end":{"line":3,"character":7}}}])");
  REQUIRE(otter::lsp::first_location(location, uri, start, end));
  CHECK(uri == "file:///a.cpp");
  CHECK(start == otter::lsp::Position{3, 2});
  CHECK(end == otter::lsp::Position{3, 7});

  auto link = nlohmann::json::parse(
      R"({"targetUri":"file:///b.cpp","targetRange":{"start":{"line":0,"character":0},"end":{"line":5,"character":0}},"targetSelectionRange":{"start":{"line":1,"character":4},"end":{"line":1,"character":9}}})");
  REQUIRE(otter::lsp::first_location(link, uri, start, end));
  CHECK(uri == "file:///b.cpp");
  CHECK(start == otter::lsp::Position{1, 4});
  CHECK(end == otter::lsp::Position{1, 9});
  CHECK_FALSE(
      otter::lsp::first_location(nlohmann::json::array(), uri, start, end));

  CHECK(otter::lsp::hover_text(nlohmann::json("sig")) == "sig");
  CHECK(otter::lsp::hover_text(nlohmann::json::parse(
            R"({"kind":"markdown","value":"**x**"})")) == "**x**");
  CHECK(otter::lsp::hover_text(nlohmann::json::parse(R"(["a","b"])")) ==
        "a\nb");
}

TEST_CASE("diagnostic store filters ranges and counts severities") {
  otter::lsp::DiagnosticStore store;
  otter::lsp::Diagnostic error;
  error.start_byte = 10;
  error.end_byte = 20;
  error.severity = otter::lsp::DiagnosticSeverity::error;
  otter::lsp::Diagnostic warning;
  warning.start_byte = 30;
  warning.end_byte = 35;
  warning.severity = otter::lsp::DiagnosticSeverity::warning;
  otter::lsp::Diagnostic zero;
  zero.start_byte = 40;
  zero.end_byte = 40;
  zero.severity = otter::lsp::DiagnosticSeverity::hint;
  store.set("file:///a", {error, warning, zero});

  CHECK(store.query("file:///a", 0, 5).empty());
  CHECK(store.query("file:///a", 15, 25).size() == 1);
  CHECK(store.query("file:///a", 0, 100).size() == 3);
  CHECK(store.query("file:///a", 38, 42).size() == 1); // zero-width still hits
  CHECK(store.query("file:///missing", 0, 100).empty());
  CHECK(store.error_count("file:///a") == 1);
  CHECK(store.warning_count("file:///a") == 1);
  store.clear("file:///a");
  CHECK(store.query("file:///a", 0, 100).empty());
}

TEST_CASE("LSP client handshake, queueing, notifications and timeouts") {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport *fake = transport.get();
  otter::lsp::LspClient client(std::move(transport));

  std::string diagnostic_uri;
  client.set_diagnostics_handler(
      [&](const std::string &uri, const nlohmann::json &params) {
        diagnostic_uri = uri;
        CHECK(params["diagnostics"].size() == 1);
      });

  REQUIRE(client.start("fake-server", {}, "/tmp", "file:///tmp", "cpp"));
  CHECK(client.state() == otter::lsp::LspClient::State::initializing);
  REQUIRE(fake->sent.size() == 1);
  const std::string initialize = frame_payload(fake->sent[0]);
  CHECK(initialize.find("\"method\":\"initialize\"") != std::string::npos);

  // didOpen arrives during the handshake: it must be queued, not dropped.
  client.did_open("file:///tmp/a.cpp", "int main() {}");

  fake->push(
      R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{"hoverProvider":true}}})");
  client.tick();
  CHECK(client.state() == otter::lsp::LspClient::State::initialized);
  CHECK(client.capabilities().hover);
  REQUIRE(fake->sent.size() == 3); // initialize, initialized, didOpen
  CHECK(frame_payload(fake->sent[1]).find("\"method\":\"initialized\"") !=
        std::string::npos);
  CHECK(frame_payload(fake->sent[2])
            .find("\"method\":\"textDocument/didOpen\"") != std::string::npos);

  fake->push(
      R"({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics","params":{"uri":"file:///tmp/a.cpp","diagnostics":[{"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":3}},"severity":1,"message":"bad"}]}})");
  client.tick();
  CHECK(diagnostic_uri == "file:///tmp/a.cpp");

  bool timed_out = false;
  client.request(
      "slow/request", nlohmann::json::object(),
      [&](const nlohmann::json &result) { timed_out = result.is_null(); },
      std::chrono::milliseconds(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  client.tick();
  CHECK(timed_out);

  fake->alive_ = false;
  client.tick();
  CHECK(client.state() == otter::lsp::LspClient::State::crashed);
  CHECK(fake->stopped == false); // the destructor stops it, not tick
}

TEST_CASE("queued didChange notifications coalesce per document") {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport *fake = transport.get();
  otter::lsp::LspClient client(std::move(transport));
  REQUIRE(client.start("fake-server", {}, "/tmp", "file:///tmp", "cpp"));

  const std::string uri = "file:///tmp/coalesce.cpp";
  client.did_open(uri, "version 0");
  for (int i = 1; i <= 5; ++i)
    client.did_change(uri, "version " + std::to_string(i));

  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
  client.tick();

  std::vector<std::string> methods;
  std::string change;
  for (const std::string &frame : fake->sent) {
    const std::string payload = frame_payload(frame);
    if (payload.find("\"method\":\"textDocument/didChange\"") !=
        std::string::npos) {
      methods.push_back("didChange");
      change = payload;
    } else if (payload.find("\"method\":\"textDocument/didOpen\"") !=
               std::string::npos) {
      methods.push_back("didOpen");
    }
  }
  // Five edits collapse into one full-sync change carrying the newest text,
  // still after the didOpen.
  REQUIRE(methods.size() == 2);
  CHECK(methods[0] == "didOpen");
  CHECK(methods[1] == "didChange");
  CHECK(change.find("\"text\":\"version 5\"") != std::string::npos);
}

TEST_CASE("a failed write on a live transport drops instead of crashing") {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport *fake = transport.get();
  otter::lsp::LspClient client(std::move(transport));
  REQUIRE(client.start("fake-server", {}, "/tmp", "file:///tmp", "cpp"));
  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
  client.tick();
  REQUIRE(client.state() == otter::lsp::LspClient::State::initialized);

  fake->send_ok = false; // full pipe, child still alive
  bool called = false;
  bool empty = false;
  const auto id = client.request(
      "textDocument/hover", {{"textDocument", {{"uri", "file:///tmp/a.cpp"}}}},
      [&](const nlohmann::json &result) {
        called = true;
        empty = result.is_null();
      });
  CHECK(id == 0);
  CHECK(called);
  CHECK(empty);
  CHECK(client.state() == otter::lsp::LspClient::State::initialized);
  CHECK_FALSE(client.crashed());

  client.did_change("file:///tmp/a.cpp", "x");
  CHECK(client.state() == otter::lsp::LspClient::State::initialized);
}

TEST_CASE("malformed JSON fields do not escape tick") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("fake", "cpp", {".cpp"}, "fake-server");

  Document doc;
  doc.insert(0, "int main() {}\n");
  const std::string path = "/tmp/otter_lsp_malformed_test.cpp";
  REQUIRE(manager.on_document_opened(doc, path));
  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
  manager.tick();
  REQUIRE(manager.client_for(doc) != nullptr);
  const std::string uri = otter::platform::path_to_uri(path);

  // "severity" must be a number; a string used to throw out of tick().
  fake->push(
      "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
      "\"params\":{\"uri\":\"" +
      uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"severity\":\"error\","
      "\"message\":\"bad\"}]}}");
  CHECK_NOTHROW(manager.tick());
  otter::lsp::LspClient *client = manager.client_for(doc);
  REQUIRE(client != nullptr);
  CHECK(client->state() == otter::lsp::LspClient::State::initialized);

  // A completion item label with the wrong type throws in
  // parse_completion_items.
  bool completion_ran = false;
  const auto id = client->request(
      "textDocument/completion", {{"textDocument", {{"uri", uri}}}},
      [&](const nlohmann::json &result) {
        completion_ran = true;
        (void)otter::lsp::parse_completion_items(result);
      });
  REQUIRE(id != 0);
  fake->push("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
             ",\"result\":[{\"label\":42}]}");
  CHECK_NOTHROW(manager.tick());
  CHECK(completion_ran);
  CHECK(client->state() == otter::lsp::LspClient::State::initialized);

  // The session still ingests well-formed diagnostics.
  fake->push(
      "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
      "\"params\":{\"uri\":\"" +
      uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"severity\":2,"
      "\"message\":\"warn\"}]}}");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().warning_count(uri) == 1);
}

TEST_CASE("LSP manager routes documents, debounces changes and reaps crashes") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("fake", "cpp", {".cpp"}, "fake-server");

  Document doc;
  doc.insert(0, "int main() {}\n");
  const std::string path = "/tmp/otter_lsp_manager_test.cpp";
  REQUIRE(manager.on_document_opened(doc, path));
  REQUIRE(fake != nullptr);
  CHECK(fake->started);
  CHECK(manager.client_count() == 1);
  CHECK(manager.has_client_for(doc));

  // Complete the handshake; the queued didOpen flushes.
  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
  manager.tick();
  REQUIRE(fake->sent.size() == 3);
  CHECK(frame_payload(fake->sent[2])
            .find("\"method\":\"textDocument/didOpen\"") != std::string::npos);

  const std::string uri = otter::platform::path_to_uri(path);
  fake->push(
      "{\"jsonrpc\":\"2.0\","
      "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
      uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"severity\":2,"
      "\"message\":\"warn\"}]}}");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().warning_count(uri) == 1);
  const auto hits = manager.diagnostics().query(uri, 0, 5);
  REQUIRE(hits.size() == 1);
  CHECK(hits[0]->start_byte == 0);
  CHECK(hits[0]->end_byte == 3);

  // A change is coalesced into one full-document didChange after 100 ms.
  doc.insert(0, "x");
  manager.on_document_changed(doc);
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  manager.tick(); // a didChange send is not a visible change
  REQUIRE(fake->sent.size() == 4);
  const std::string change = frame_payload(fake->sent[3]);
  CHECK(change.find("\"method\":\"textDocument/didChange\"") !=
        std::string::npos);
  CHECK(change.find("\"text\":\"xint main() {}\\n\"") != std::string::npos);

  // A dead server drops its diagnostics and its document mapping.
  fake->alive_ = false;
  CHECK(manager.tick());
  CHECK(manager.client_count() == 0);
  CHECK(manager.diagnostics().query(uri, 0, 100).empty());
  CHECK_FALSE(manager.has_client_for(doc));
}

TEST_CASE("provider args answer at launch; a dead provider launch falls "
          "back once") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  int provider_calls = 0, fallback_calls = 0;
  manager.register_server(
      "fake", "cpp", {".cpp"}, "fake-server",
      [&] {
        ++provider_calls;
        return std::vector<std::string>{"--doc=/types"};
      },
      [&] {
        ++fallback_calls;
        return std::vector<std::string>{"--configpath=/types/config.lua"};
      });
  // The plain-vector spelling keeps compiling unchanged.
  manager.register_server("plain", "c", {".c"}, "plain-server",
                          std::vector<std::string>{"--stdio"});

  Document doc;
  doc.insert(0, "int main() {}\n");
  REQUIRE(manager.on_document_opened(doc, "/tmp/otter_doc_test.cpp"));
  CHECK(provider_calls == 1);
  CHECK(fallback_calls == 0);
  CHECK(fake->start_args == std::vector<std::string>{"--doc=/types"});

  // The provider launch dies: the next launch takes the fallback, once.
  fake->alive_ = false;
  CHECK(manager.tick()); // the reap arms the fallback
  CHECK(manager.client_count() == 0);
  REQUIRE(manager.on_document_opened(doc, "/tmp/otter_doc_test.cpp"));
  CHECK(fake->start_args ==
        std::vector<std::string>{"--configpath=/types/config.lua"});
  CHECK(fallback_calls == 1);

  // The restart is spent: the provider answers again.
  fake->alive_ = false;
  CHECK(manager.tick());
  REQUIRE(manager.on_document_opened(doc, "/tmp/otter_doc_test.cpp"));
  CHECK(fake->start_args == std::vector<std::string>{"--doc=/types"});
  CHECK(provider_calls == 1 + 1);
  CHECK(fallback_calls == 1);
}

TEST_CASE("integration: lua-language-server serves the shipped types") {
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs lua-language-server and a working subprocess
  int rc = 0;
#ifdef _WIN32
  rc = std::system("where /q lua-language-server");
#else
  rc = std::system("command -v lua-language-server >/dev/null 2>&1");
#endif
  if (rc != 0)
    return; // installed check: the gated case stays silent without it

  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE_FALSE(exe_dir.empty());
  REQUIRE(std::filesystem::exists(exe_dir / "types" / "otter.lua"));
  const std::string types = (exe_dir / "types").generic_string();

  otter::lsp::LspManager manager; // the real stdio transport
  manager.register_server(
      "lua-language-server", "lua", {".lua"}, "lua-language-server",
      [types] { return std::vector<std::string>{"--doc=" + types}; },
      [types] {
        return std::vector<std::string>{
            "--configpath=" +
            (std::filesystem::path(types) / "config.lua").generic_string()};
      });

  const auto path =
      std::filesystem::temp_directory_path() / "otter_lsp_types.lua";
  {
    std::ofstream out(path);
    out << "local otter = 1\n";
  }
  Document doc;
  doc.insert(0, "local otter = 1\n");
  REQUIRE(manager.on_document_opened(doc, path.string()));

  // The --doc launch initializes (or, if the server rejected --doc, the
  // armed fallback restart answers on the re-open).
  auto initialized = [&] {
    for (int i = 0; i < 200; ++i) {
      manager.tick();
      const auto *client = manager.client_for(doc);
      if (client != nullptr &&
          client->state() == otter::lsp::LspClient::State::initialized)
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
  };
  bool ok = initialized();
  if (!ok) {
    manager.tick(); // reap -> the fallback arms
    REQUIRE(manager.on_document_opened(doc, path.string()));
    ok = initialized();
  }
  CHECK(ok);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("integration: clangd publishes diagnostics") {
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const auto path =
      std::filesystem::temp_directory_path() / "otter_lsp_integration.cpp";
  const std::string text = "int main() { int x = ; return 0; }\n";
  {
    std::ofstream out(path);
    out << text;
  }

  Document doc;
  doc.insert(0, text);
  otter::lsp::LspManager manager; // the real stdio transport
  manager.register_server("clangd", "cpp", {".cpp", ".c", ".h", ".hpp"},
                          "clangd");
  REQUIRE(manager.on_document_opened(doc, path.string()));

  const std::string uri = otter::platform::path_to_uri(path);
  for (int i = 0; i < 200 && manager.diagnostics().error_count(uri) == 0; ++i) {
    manager.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(manager.diagnostics().error_count(uri) > 0);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("integration: clangd answers references and rename") {
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const auto path = std::filesystem::temp_directory_path() /
                    "otter_lsp_refs_integration.cpp";
  const std::string text =
      "int helper() { return 1; }\nint main() { return helper(); }\n";
  {
    std::ofstream out(path);
    out << text;
  }
  Document doc;
  doc.insert(0, text);
  otter::lsp::LspManager manager; // the real stdio transport
  manager.register_server("clangd", "cpp", {".cpp", ".c", ".h", ".hpp"},
                          "clangd");
  REQUIRE(manager.on_document_opened(doc, path.string()));
  otter::lsp::LspClient *client = manager.client_for(doc);
  REQUIRE(client != nullptr);
  for (int i = 0;
       i < 200 &&
       client->state() != otter::lsp::LspClient::State::initialized;
       ++i) {
    manager.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  REQUIRE(client->state() == otter::lsp::LspClient::State::initialized);
  REQUIRE(client->capabilities().references);
  REQUIRE(client->capabilities().rename);

  const std::string uri = otter::platform::path_to_uri(path);
  // The call site's helper name (mid-name: +2 bytes from the rfind).
  const otter::lsp::Position pos =
      otter::lsp::to_lsp_position(doc, text.rfind("helper") + 2);
  const nlohmann::json ref_params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"context", {{"includeDeclaration", true}}},
  };
  int hits = -1;
  client->request(
      "textDocument/references", ref_params,
      [&](const nlohmann::json &result) {
        hits = static_cast<int>(otter::lsp::parse_references(result).size());
      },
      std::chrono::seconds(5));
  for (int i = 0; i < 200 && hits < 0; ++i) {
    manager.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(hits >= 2); // the declaration plus the call

  const nlohmann::json rename_params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"newName", "renamed"},
  };
  int edited_files = -1;
  client->request(
      "textDocument/rename", rename_params,
      [&](const nlohmann::json &result) {
        edited_files = static_cast<int>(
            otter::lsp::parse_workspace_edit(result).size());
      },
      std::chrono::seconds(5));
  for (int i = 0; i < 200 && edited_files < 0; ++i) {
    manager.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(edited_files >= 1);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("pull diagnostics are requested and ingested") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("pull", "cpp", {".cpp"}, "pull-server");

  Document doc;
  doc.insert(0, "int x = ;\n");
  const std::string path = "/tmp/otter_lsp_pull_test.cpp";
  REQUIRE(manager.on_document_opened(doc, path));
  fake->push(
      R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{"diagnosticProvider":{}}}})");
  manager.tick();

  const std::string uri = otter::platform::path_to_uri(path);
  manager.on_document_changed(doc);
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  manager.tick();

  bool requested = false;
  for (const std::string &frame : fake->sent) {
    if (frame_payload(frame).find("\"method\":\"textDocument/diagnostic\"") !=
        std::string::npos)
      requested = true;
  }
  CHECK(requested);

  // initialize = id 1; the pull request is the next request (notifications
  // do not consume ids).
  fake->push(
      R"({"jsonrpc":"2.0","id":2,"result":{"kind":"full","items":[{"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":3}},"severity":1,"message":"pull error"}]}})");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().error_count(uri) == 1);
}

TEST_CASE("filenames claim a file ahead of its extension") {
  otter::lsp::LspManager manager;
  const std::size_t generation = manager.config_generation();
  manager.register_server("lua", "lua", {".lua"}, "lua-language-server");
  CHECK(manager.config_generation() == generation + 1);
  manager.register_server("xmake", "lua", {".lua"}, {"xmake.lua"},
                          "lua-language-server",
                          otter::lsp::LspManager::Args_source{});

  CHECK(manager.server_for_path("/p/xmake.lua") == "xmake");
  CHECK(manager.server_for_path("/p/XMAKE.LUA") == "xmake");
  CHECK(manager.server_for_path("/p/xmake.lua.bak").empty());
  CHECK(manager.server_for_path("/p/xmake_backup.lua") == "lua");
  CHECK(manager.server_for_path("/p/init.lua") == "lua");
  CHECK(manager.server_for_path("/p/no_extension").empty());

  // A later registration by name replaces the config in place.
  manager.register_server("xmake", "lua", {".lua"}, {"build.lua"},
                          "lua-language-server",
                          otter::lsp::LspManager::Args_source{});
  CHECK(manager.server_for_path("/p/build.lua") == "xmake");
  CHECK(manager.server_for_path("/p/xmake.lua") == "lua");
}

TEST_CASE("glob patterns claim a subtree ahead of the extension") {
  otter::lsp::LspManager manager;
  manager.register_server("lua", "lua", {".lua"}, "lua-language-server");
  manager.register_server("xmake", "lua", {".lua"}, "lua-language-server",
                          otter::lsp::LspManager::Args_source{},
                          otter::lsp::LspManager::Args_source{},
                          std::vector<std::string>{},
                          {"xmake/**", "*.gen.lua"});

  CHECK(manager.server_for_path("/p/xmake/targets/log.lua") == "xmake");
  CHECK(manager.server_for_path("/p/xmake/packages.lua") == "xmake");
  // Windows separators normalize before matching.
  CHECK(manager.server_for_path("C:\\p\\xmake\\targets\\ui.lua") == "xmake");
  CHECK(manager.server_for_path("/p/src/foo.lua") == "lua");
  // Bare patterns match the basename.
  CHECK(manager.server_for_path("/p/src/schema.gen.lua") == "xmake");
  CHECK(manager.server_for_path("/other/xmake.lua") == "lua");
}

TEST_CASE("restart drops stale clients and reopens the document") {
  int stops = 0;
  std::vector<std::vector<std::string>> start_lists;
  struct RecordingTransport : FakeTransport {
    int *stops = nullptr;
    std::vector<std::vector<std::string>> *start_lists = nullptr;
    bool start(const std::string &command, const std::vector<std::string> &args,
               const std::string &cwd) override {
      start_lists->push_back(args);
      return FakeTransport::start(command, args, cwd);
    }
    void stop() override {
      ++*stops;
      FakeTransport::stop();
    }
  };
  otter::lsp::LspManager manager([&] {
    auto transport = std::make_unique<RecordingTransport>();
    transport->stops = &stops;
    transport->start_lists = &start_lists;
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("a", "lua", {".lua"}, "first-server");
  Document doc;
  doc.insert(0, "x\n");
  const std::string path = "/tmp/otter_lsp_restart.lua";
  REQUIRE(manager.on_document_opened(doc, path));
  REQUIRE(start_lists.size() == 1);

  manager.register_server("a", "lua", {".lua"}, "second-server",
                          std::vector<std::string>{"--new"});
  REQUIRE(manager.restart(doc, path));
  REQUIRE(start_lists.size() == 2);
  CHECK(start_lists[1] == std::vector<std::string>{"--new"});
  CHECK(stops == 1);
  CHECK(manager.client_count() == 1);
}

TEST_CASE("diagnostics for a background session's URI land in the store; "
          "close and restart clear them") {
  // Diagnostics never route through the tab landing at all: they arrive in
  // the URI-keyed DiagnosticStore whenever an open session exists and are
  // rendered on activation, so an in-flight batch for a session whose tab
  // went to the background lands exactly like the active one's. This is a
  // test-only pin of that property.
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("fake", "cpp", {".cpp"}, "fake-server");

  // Two sessions under one client: `active` stands for the tab on screen,
  // `background` for the one the user just switched away from.
  Document active;
  active.insert(0, "int main() {}\n");
  Document background;
  background.insert(0, "int other() {}\n");
  const std::string active_path = "/tmp/otter_lsp_land_active.cpp";
  const std::string background_path = "/tmp/otter_lsp_land_background.cpp";
  REQUIRE(manager.on_document_opened(active, active_path));
  REQUIRE(manager.on_document_opened(background, background_path));
  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{}}})");
  manager.tick();

  // Diagnostics naming the background session's URI ingest normally.
  const std::string background_uri =
      otter::platform::path_to_uri(background_path);
  fake->push(
      "{\"jsonrpc\":\"2.0\","
      "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
      background_uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":3}},\"severity\":2,"
      "\"message\":\"warn\"}]}}");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().warning_count(background_uri) == 1);

  // A batch for the active session's URI lands the same way.
  const std::string active_uri = otter::platform::path_to_uri(active_path);
  fake->push(
      "{\"jsonrpc\":\"2.0\","
      "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
      active_uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":4}},\"severity\":1,"
      "\"message\":\"err\"}]}}");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().error_count(active_uri) == 1);

  // Closing the background session clears its URI's diagnostics; the
  // active session's entry is untouched.
  manager.on_document_closed(background);
  CHECK(manager.diagnostics().query(background_uri, 0, 100).empty());
  CHECK(manager.diagnostics().error_count(active_uri) == 1);

  // A restart drops every client and wipes the whole store, then re-opens
  // the surviving session.
  manager.on_document_opened(active, active_path);
  fake->push(R"({"jsonrpc":"2.0","id":2,"result":{"capabilities":{}}})");
  manager.tick();
  fake->push(
      "{\"jsonrpc\":\"2.0\","
      "\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
      active_uri +
      "\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
      "\"end\":{\"line\":0,\"character\":4}},\"severity\":1,"
      "\"message\":\"err again\"}]}}");
  CHECK(manager.tick());
  CHECK(manager.diagnostics().error_count(active_uri) == 1);

  manager.restart(active, active_path);
  CHECK(manager.diagnostics().query(active_uri, 0, 100).empty());
}

TEST_CASE("references and rename capabilities and request frames") {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport *fake = transport.get();
  otter::lsp::LspClient client(std::move(transport));
  REQUIRE(client.start("fake-server", {}, "/tmp", "file:///tmp", "cpp"));
  // renameProvider in its object form ({prepareProvider}) counts as support.
  fake->push(
      R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{"referencesProvider":true,"renameProvider":{"prepareProvider":true}}}})");
  client.tick();
  CHECK(client.state() == otter::lsp::LspClient::State::initialized);
  CHECK(client.capabilities().references);
  CHECK(client.capabilities().rename);

  bool references_answered = false;
  const nlohmann::json ref_params = {
      {"textDocument", {{"uri", "file:///tmp/a.cpp"}}},
      {"position", {{"line", 1}, {"character", 2}}},
      {"context", {{"includeDeclaration", true}}},
  };
  client.request(
      "textDocument/references", ref_params,
      [&](const nlohmann::json &result) {
        references_answered = result.is_array();
      },
      std::chrono::seconds(1));
  const std::string ref_frame = frame_payload(fake->sent.back());
  CHECK(ref_frame.find("\"method\":\"textDocument/references\"") !=
        std::string::npos);
  CHECK(ref_frame.find("\"includeDeclaration\":true") != std::string::npos);
  fake->push(R"({"jsonrpc":"2.0","id":2,"result":[]})");
  client.tick();
  CHECK(references_answered);

  bool rename_answered = false;
  const nlohmann::json rename_params = {
      {"textDocument", {{"uri", "file:///tmp/a.cpp"}}},
      {"position", {{"line", 0}, {"character", 0}}},
      {"newName", "zulu"},
  };
  client.request(
      "textDocument/rename", rename_params,
      [&](const nlohmann::json &result) {
        rename_answered = result.is_object();
      },
      std::chrono::seconds(1));
  const std::string rename_frame = frame_payload(fake->sent.back());
  CHECK(rename_frame.find("\"method\":\"textDocument/rename\"") !=
        std::string::npos);
  CHECK(rename_frame.find("\"newName\":\"zulu\"") != std::string::npos);
  fake->push(
      R"({"jsonrpc":"2.0","id":3,"result":{"changes":{}}})");
  client.tick();
  CHECK(rename_answered);
}

TEST_CASE("the plain-text position mapping clamps like the document form") {
  const std::string text = "ab\ncd\xe4\xb8\xad\n\xf0\x9f\x98\x80z\n";
  using otter::lsp::Position;
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{0, 0}) ==
        0);
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{0, 1}) ==
        1);
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{1, 2}) ==
        5); // past the CJK char: clamped to its end
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{1, 9}) ==
        8); // past the line end: clamped to the line's end
  // The astral emoji is two UTF-16 units; a position inside it clamps.
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{2, 1}) ==
        9);
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{2, 2}) ==
        13);
  // Past EOF: the end of the text.
  CHECK(otter::lsp::from_lsp_position(std::string_view(text), Position{9, 0}) ==
        text.size());
}

TEST_CASE("references and workspace-edit response shapes") {
  using otter::lsp::Position;
  auto refs = otter::lsp::parse_references(nlohmann::json::parse(
      R"([{"uri":"file:///a.cpp","range":{"start":{"line":3,"character":2},"end":{"line":3,"character":7}}},{"uri":"","range":{}},{"nope":1}])"));
  REQUIRE(refs.size() == 1);
  CHECK(refs[0].uri == "file:///a.cpp");
  CHECK(refs[0].start == Position{3, 2});
  CHECK(refs[0].end == Position{3, 7});
  CHECK(otter::lsp::parse_references(nlohmann::json()).empty());
  CHECK(otter::lsp::parse_references(nlohmann::json::parse("null")).empty());

  auto changes = otter::lsp::parse_workspace_edit(nlohmann::json::parse(
      R"({"changes":{"file:///a.cpp":[{"range":{"start":{"line":0,"character":1},"end":{"line":0,"character":4}},"newText":"baz"},{"range":{"start":{"line":2,"character":0},"end":{"line":2,"character":2}},"newText":"baz"}]}})"));
  REQUIRE(changes.size() == 1);
  CHECK(changes[0].uri == "file:///a.cpp");
  REQUIRE(changes[0].edits.size() == 2);
  CHECK(changes[0].edits[0].start == Position{0, 1});
  CHECK(changes[0].edits[0].new_text == "baz");
  CHECK(changes[0].edits[1].start == Position{2, 0});

  auto doc_changes = otter::lsp::parse_workspace_edit(nlohmann::json::parse(
      R"({"documentChanges":[{"textDocument":{"uri":"file:///b.cpp","version":1},"edits":[{"range":{"start":{"line":1,"character":0},"end":{"line":1,"character":1}},"newText":"q"}]},{"kind":"create","uri":"file:///c.cpp"}]})"));
  REQUIRE(doc_changes.size() == 1);
  CHECK(doc_changes[0].uri == "file:///b.cpp");
  REQUIRE(doc_changes[0].edits.size() == 1);
  CHECK(doc_changes[0].edits[0].new_text == "q");
  CHECK(otter::lsp::parse_workspace_edit(nlohmann::json()).empty());
}

TEST_CASE("editing capabilities and signature trigger characters") {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport *fake = transport.get();
  otter::lsp::LspClient client(std::move(transport));
  REQUIRE(client.start("fake-server", {}, "/tmp", "file:///tmp", "cpp"));
  const std::string initialize = frame_payload(fake->sent[0]);
  // The client advertises the features it knows how to consume.
  CHECK(initialize.find("\"formatting\"") != std::string::npos);
  CHECK(initialize.find("\"rangeFormatting\"") != std::string::npos);
  CHECK(initialize.find("\"codeActionLiteralSupport\"") != std::string::npos);
  CHECK(initialize.find("\"signatureHelp\"") != std::string::npos);

  fake->push(R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{
    "documentFormattingProvider":true,
    "documentRangeFormattingProvider":{"workDoneProgress":false},
    "codeActionProvider":{"codeActionKinds":["quickfix"]},
    "signatureHelpProvider":{"triggerCharacters":["(",":"]}}}})");
  client.tick();
  CHECK(client.state() == otter::lsp::LspClient::State::initialized);
  CHECK(client.capabilities().formatting);
  CHECK(client.capabilities().formatting_range);
  CHECK(client.capabilities().code_action);
  CHECK(client.capabilities().signature_help);
  REQUIRE(client.capabilities().signature_triggers.size() == 2);
  CHECK(client.capabilities().signature_triggers[0] == "(");
  CHECK(client.capabilities().signature_triggers[1] == ":");
}

TEST_CASE("formatting, code actions and signature help response shapes") {
  using otter::lsp::Position;
  auto edits = otter::lsp::parse_text_edits(nlohmann::json::parse(
      R"([{"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":3}},"newText":"int"},{"range":{"start":{"line":2,"character":0},"end":{"line":2,"character":1}},"newText":"  x"}])"));
  REQUIRE(edits.size() == 2);
  CHECK(edits[0].start == Position{0, 0});
  CHECK(edits[0].new_text == "int");
  CHECK(edits[1].new_text == "  x");
  CHECK(otter::lsp::parse_text_edits(nlohmann::json()).empty());

  auto actions = otter::lsp::parse_code_actions(nlohmann::json::parse(R"([
    {"title":"Add include","kind":"quickfix","edit":{"changes":{"file:///a.cpp":[{"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":0}},"newText":"#include <vector>\n"}]}}},
    {"title":"Run fix","command":{"title":"Run fix","command":"clangd.applyFix","arguments":[{"id":7}]}},
    {"title":"Bare","command":"server.command","arguments":["--flag"]},
    {"title":"Disabled","disabled":true,"command":"x"},
    {"title":"Disabled object","disabled":{"reason":"unsupported"},"command":"x"},
    {"title":"Empty"}
  ])"));
  REQUIRE(actions.size() == 3);
  CHECK(actions[0].title == "Add include");
  CHECK(actions[0].kind == "quickfix");
  REQUIRE(actions[0].edit.size() == 1);
  CHECK(actions[0].edit[0].edits.size() == 1);
  CHECK(actions[1].command == "clangd.applyFix");
  CHECK(actions[1].arguments == R"([{"id":7}])");
  CHECK(actions[2].command == "server.command");
  CHECK(actions[2].arguments == R"(["--flag"])");
  CHECK(actions[2].edit.empty());
  CHECK(otter::lsp::parse_code_actions(nlohmann::json()).empty());

  auto signature = otter::lsp::signature_help_text(nlohmann::json::parse(
      R"j({"signatures":[{"label":"foo(int x)","parameters":[{"label":"x"},{"label":[4,9]}]}],"activeSignature":0,"activeParameter":1})j"));
  CHECK(signature.find("foo(int x)") != std::string::npos);
  CHECK(signature.find("x, [int x]") != std::string::npos);
  // An out-of-range activeSignature falls back to the first one; no
  // signatures at all is an empty tooltip.
  auto fallback = otter::lsp::signature_help_text(nlohmann::json::parse(
      R"j({"signatures":[{"label":"ok()"}],"activeSignature":9})j"));
  CHECK(fallback == "ok()");
  CHECK(otter::lsp::signature_help_text(
            nlohmann::json::parse(R"({"signatures":[]})"))
            .empty());
  CHECK(otter::lsp::signature_help_text(nlohmann::json()).empty());
}

TEST_CASE("clients key by (server, workspace root)") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("srv", "cpp", {".cpp"}, "srv");
  const auto fresh_dir = [](const char *name) {
    const auto dir = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.string();
  };
  const std::string dir_a = fresh_dir("otter_lsp_root_a");
  const std::string dir_b = fresh_dir("otter_lsp_root_b");
  Document a;
  Document b;
  Document c;
  a.insert(0, "int a;\n");
  b.insert(0, "int b;\n");
  c.insert(0, "int c;\n");
  REQUIRE(manager.on_document_opened(a, dir_a + "/a.cpp"));
  REQUIRE(manager.on_document_opened(b, dir_a + "/b.cpp"));
  CHECK(manager.client_count() == 1); // one root, one server instance
  REQUIRE(manager.on_document_opened(c, dir_b + "/c.cpp"));
  CHECK(manager.client_count() == 2); // a second directory gets its own
  // Closing a root's last document recycles that instance only.
  manager.on_document_closed(c);
  CHECK(manager.client_count() == 1);
  CHECK(manager.has_client_for(a));
  CHECK(manager.has_client_for(b));
}

TEST_CASE("the workspace root is the shared launch root for its documents") {
  FakeTransport *fake = nullptr;
  otter::lsp::LspManager manager([&fake] {
    auto transport = std::make_unique<FakeTransport>();
    fake = transport.get();
    return std::unique_ptr<otter::lsp::Transport>(std::move(transport));
  });
  manager.register_server("srv", "cpp", {".cpp"}, "srv");
  const auto dir = std::filesystem::temp_directory_path() / "otter_lsp_ws";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::string workspace = dir.string();
  manager.set_workspace_root(workspace);
  Document a;
  Document b;
  a.insert(0, "int a;\n");
  b.insert(0, "int b;\n");
  // Two different subdirectories of one workspace ride ONE instance: the
  // server indexes the workspace, not the file's folder.
  REQUIRE(manager.on_document_opened(a, workspace + "/src/a.cpp"));
  REQUIRE(manager.on_document_opened(b, workspace + "/tests/b.cpp"));
  CHECK(manager.client_count() == 1);
}
