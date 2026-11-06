#include "history/manifest.h"

#include <charconv>
#include <cstdio>
#include <functional>
#include <limits>

#include "file/file.h"

namespace otter::history {

namespace {

void append_utf8(std::string &out, unsigned cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// Minimal strict JSON reader for the manifest schema. Only the escapes
// the writer produces are accepted (plus \u for robustness); anything
// else rejects the file, and the caller starts the journal over.
class Reader {
public:
  explicit Reader(std::string_view text) : text_(text) {}

  bool at_end() {
    ws();
    return i_ >= text_.size();
  }

  bool object(const std::function<bool(std::string_view)> &member) {
    if (!eat('{'))
      return false;
    ws();
    if (eat('}'))
      return true;
    for (;;) {
      std::string key;
      if (!string(key) || !eat(':'))
        return false;
      if (!member(key))
        return false;
      ws();
      if (eat('}'))
        return true;
      if (!eat(','))
        return false;
    }
  }

  bool array(const std::function<bool()> &element) {
    if (!eat('['))
      return false;
    ws();
    if (eat(']'))
      return true;
    for (;;) {
      if (!element())
        return false;
      ws();
      if (eat(']'))
        return true;
      if (!eat(','))
        return false;
    }
  }

  bool string(std::string &out) {
    ws();
    if (i_ >= text_.size() || text_[i_] != '"')
      return false;
    ++i_;
    out.clear();
    while (i_ < text_.size()) {
      const char c = text_[i_++];
      if (c == '"')
        return true;
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (i_ >= text_.size())
        return false;
      switch (text_[i_++]) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case '/':
        out.push_back('/');
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'u': {
        if (i_ + 4 > text_.size())
          return false;
        unsigned cp = 0;
        for (int k = 0; k < 4; ++k) {
          const char h = text_[i_++];
          cp <<= 4;
          if (h >= '0' && h <= '9')
            cp |= static_cast<unsigned>(h - '0');
          else if (h >= 'a' && h <= 'f')
            cp |= static_cast<unsigned>(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F')
            cp |= static_cast<unsigned>(h - 'A' + 10);
          else
            return false;
        }
        append_utf8(out, cp);
        break;
      }
      default:
        return false;
      }
    }
    return false;
  }

  bool u64(std::uint64_t &out) {
    ws();
    const std::size_t start = i_;
    while (i_ < text_.size() && text_[i_] >= '0' && text_[i_] <= '9')
      ++i_;
    if (start == i_)
      return false;
    const auto *first = text_.data() + start;
    const auto *last = text_.data() + i_;
    return std::from_chars(first, last, out).ec == std::errc{};
  }

  bool i64(std::int64_t &out) {
    ws();
    const std::size_t start = i_;
    if (i_ < text_.size() && text_[i_] == '-')
      ++i_;
    const std::size_t digits = i_;
    while (i_ < text_.size() && text_[i_] >= '0' && text_[i_] <= '9')
      ++i_;
    if (digits == i_)
      return false;
    const auto *first = text_.data() + start;
    const auto *last = text_.data() + i_;
    return std::from_chars(first, last, out).ec == std::errc{};
  }

  bool skip_value() {
    ws();
    if (i_ >= text_.size())
      return false;
    switch (text_[i_]) {
    case '"': {
      std::string ignored;
      return string(ignored);
    }
    case '{':
      return object([this](std::string_view) { return skip_value(); });
    case '[':
      return array([this] { return skip_value(); });
    case 't':
      if (text_.substr(i_, 4) == "true") {
        i_ += 4;
        return true;
      }
      return false;
    case 'f':
      if (text_.substr(i_, 5) == "false") {
        i_ += 5;
        return true;
      }
      return false;
    case 'n':
      if (text_.substr(i_, 4) == "null") {
        i_ += 4;
        return true;
      }
      return false;
    default: {
      std::uint64_t ignored = 0;
      return u64(ignored);
    }
    }
  }

private:
  void ws() {
    while (i_ < text_.size() && (text_[i_] == ' ' || text_[i_] == '\t' ||
                                 text_[i_] == '\n' || text_[i_] == '\r'))
      ++i_;
  }
  bool eat(char c) {
    ws();
    if (i_ < text_.size() && text_[i_] == c) {
      ++i_;
      return true;
    }
    return false;
  }

  std::string_view text_;
  std::size_t i_ = 0;
};

std::string escape_json(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const unsigned char c : s) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
        out += buf;
      } else {
        out.push_back(static_cast<char>(c));
      }
    }
  }
  return out;
}

bool parse_u32(Reader &r, std::uint32_t &out) {
  std::uint64_t v = 0;
  if (!r.u64(v) || v > std::numeric_limits<std::uint32_t>::max())
    return false;
  out = static_cast<std::uint32_t>(v);
  return true;
}

bool parse_names(Reader &r, std::vector<std::string> &out) {
  return r.array([&] {
    std::string name;
    if (!r.string(name))
      return false;
    out.push_back(std::move(name));
    return true;
  });
}

} // namespace

std::string serialize_manifest(const Manifest &m) {
  std::string out;
  out += "{\"version\":";
  out += std::to_string(m.version);
  out += ",\"doc_id\":\"";
  out += escape_json(m.doc_id);
  out += "\",\"base_doc_hash\":\"";
  out += escape_json(m.base_doc_hash);
  out += "\",\"base_doc_size\":";
  out += std::to_string(m.base_doc_size);
  out += ",\"base_doc_mtime_ns\":";
  out += std::to_string(m.base_doc_mtime_ns);
  out += ",\"base_doc_file_id\":\"";
  out += escape_json(m.base_doc_file_id);
  out += "\",\"base_block_size\":";
  out += std::to_string(m.base_block_size);
  out += ",\"base_block_count\":";
  out += std::to_string(m.base_block_count);
  out += ",\"base_blocks_file\":\"";
  out += escape_json(m.base_blocks_file);
  out += "\",\"base_blocks_digest\":\"";
  out += escape_json(m.base_blocks_digest);
  out += "\",\"generation\":";
  out += std::to_string(m.generation);
  out += ",\"base_seq\":";
  out += std::to_string(m.base_seq);
  out += ",\"head_seq\":";
  out += std::to_string(m.head_seq);
  out += ",\"durable_seq\":";
  out += std::to_string(m.durable_seq);
  out += ",\"segments\":[";
  for (std::size_t i = 0; i < m.segments.size(); ++i) {
    if (i > 0)
      out += ',';
    out += '"';
    out += escape_json(m.segments[i]);
    out += '"';
  }
  out += "],\"wals\":[";
  for (std::size_t i = 0; i < m.wals.size(); ++i) {
    if (i > 0)
      out += ',';
    out += '"';
    out += escape_json(m.wals[i]);
    out += '"';
  }
  out += "]}";
  return out;
}

std::optional<Manifest> parse_manifest(std::string_view text) {
  Reader r(text);
  Manifest m;
  bool saw_version = false;
  const bool ok = r.object([&](std::string_view key) {
    if (key == "version") {
      saw_version = true;
      return parse_u32(r, m.version);
    }
    if (key == "doc_id")
      return r.string(m.doc_id);
    if (key == "base_doc_hash")
      return r.string(m.base_doc_hash);
    if (key == "base_doc_size")
      return r.u64(m.base_doc_size);
    if (key == "base_doc_mtime_ns")
      return r.i64(m.base_doc_mtime_ns);
    if (key == "base_doc_file_id")
      return r.string(m.base_doc_file_id);
    if (key == "base_block_size")
      return r.u64(m.base_block_size);
    if (key == "base_block_count")
      return r.u64(m.base_block_count);
    if (key == "base_blocks_file")
      return r.string(m.base_blocks_file);
    if (key == "base_blocks_digest")
      return r.string(m.base_blocks_digest);
    if (key == "generation")
      return r.u64(m.generation);
    if (key == "base_seq")
      return r.u64(m.base_seq);
    if (key == "head_seq")
      return r.u64(m.head_seq);
    if (key == "durable_seq")
      return r.u64(m.durable_seq);
    if (key == "segments")
      return parse_names(r, m.segments);
    if (key == "wals")
      return parse_names(r, m.wals);
    return r.skip_value();
  });
  if (!ok || !r.at_end() || !saw_version || m.version != 3)
    return std::nullopt;
  return m;
}

Result<Manifest> read_manifest(const std::string &path) {
  auto text = file::read_all(path);
  if (!text)
    return std::unexpected(
        Error{Error_code::io, path, file::message(text.error())});
  auto parsed = parse_manifest(*text);
  if (!parsed)
    return std::unexpected(
        Error{Error_code::corrupt, path, "invalid manifest"});
  return std::move(*parsed);
}

Result<void> save_manifest(const std::string &path, const Manifest &m) {
  auto saved = file::write_atomic(path, serialize_manifest(m));
  if (!saved)
    return std::unexpected(
        Error{Error_code::io, path, file::message(saved.error())});
  return {};
}

} // namespace otter::history
