// See lua_types_gen.h. Everything here is pure text: no Lua state, no App.
#include "script/lua_types_gen.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_map>

namespace otter::script {
namespace {

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)); }

std::string trim(std::string_view s) {
  std::size_t first = 0;
  std::size_t last = s.size();
  while (first < last && is_space(s[first]))
    ++first;
  while (last > first && is_space(s[last - 1]))
    --last;
  return std::string(s.substr(first, last - first));
}

// Splits on `sep` at bracket depth 0, so `table<string, ...>` and
// `{a: X, b: Y}` keep their inner commas in one token.
std::vector<std::string> split_top_level(std::string_view s, char sep) {
  std::vector<std::string> out;
  int depth = 0;
  std::string current;
  for (const char c : s) {
    if (c == '{' || c == '[' || c == '(' || c == '<')
      ++depth;
    else if ((c == '}' || c == ']' || c == ')' || c == '>') && depth > 0)
      --depth;
    if (c == sep && depth == 0) {
      out.push_back(trim(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!trim(current).empty())
    out.push_back(trim(current));
  return out;
}

// The canonical spelling of one bare type token. Lua has a single numeric
// type and LuaLS accepts `number` everywhere it accepts `integer`, but the
// annotations are not interchangeable in the other direction: `integer`
// rejects a genuine float (otter.layout.resize's 0.05–0.95 ratio). So the
// manifest must say which one it means — `number` stays `number`, and only
// a row spelled `integer` is annotated as such (the generator must not fold
// one into the other). `bool` is not a Lua type.
std::string canonical_scalar(std::string type) {
  if (type == "bool")
    return "boolean";
  return type;
}

Canonical_param parse_param(std::string token, std::size_t index) {
  token = trim(token);
  // `[T]` is an unnamed optional argument in the manifest; no name can be
  // recovered, so synthesize one (the shipped rows are named instead).
  if (token.size() >= 2 && token.front() == '[' && token.back() == ']')
    return {"arg" + std::to_string(index + 1),
            canonical_scalar(trim(token.substr(1, token.size() - 2))) + "?"};

  bool optional = false;
  if (!token.empty() && token.back() == '=') {
    optional = true;
    token = trim(token.substr(0, token.size() - 1));
  }
  // `{mode?}=` / `{override?}=`: a trailing options table whose field is
  // spelled inside the braces. The Lua surface names it `opts`.
  if (token.size() >= 2 && token.front() == '{' && token.back() == '}')
    return {"opts", optional ? "table?" : "table"};

  std::string name;
  std::string type;
  const auto colon = token.find(':');
  if (colon == std::string::npos) {
    name = token;
    type = "any"; // an untyped parameter is `any` on the Lua surface
  } else {
    name = trim(token.substr(0, colon));
    type = trim(token.substr(colon + 1));
  }
  if (!name.empty() && name.back() == '?') {
    name.pop_back();
    optional = true;
  }
  if (!type.empty() && type.back() == '?') {
    type.pop_back();
    optional = true;
  }
  type = canonical_scalar(type);
  if (type.empty())
    type = "any";
  if (optional)
    type += '?';
  return {name, type};
}

// The type token of a `---@param`/`---@return` payload: everything up to the
// first depth-0 whitespace (structured types contain spaces inside braces).
std::string first_type_token(std::string_view payload) {
  int depth = 0;
  std::size_t i = 0;
  for (; i < payload.size(); ++i) {
    const char c = payload[i];
    if (c == '{' || c == '[' || c == '(' || c == '<')
      ++depth;
    else if ((c == '}' || c == ']' || c == ')' || c == '>') && depth > 0)
      --depth;
    else if (depth == 0 && is_space(c))
      break;
  }
  return std::string(payload.substr(0, i));
}

std::string param_payload(std::string_view line) {
  return trim(line.substr(std::string_view("---@param").size()));
}

std::string return_payload(std::string_view line) {
  return trim(line.substr(std::string_view("---@return").size()));
}

bool starts_with(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// The hand-written prose trailing a type on the same annotation line
// (` -- {...}` on a param, ` id (0 when ...)` on a return). Kept verbatim.
std::string param_prose(std::string_view line) {
  const auto at = line.find(" --");
  return at == std::string_view::npos ? std::string{}
                                      : std::string(line.substr(at));
}

std::string return_rest(std::string_view line) {
  const std::string payload = return_payload(line);
  const std::string type = first_type_token(payload);
  return payload.substr(type.size());
}

const ApiEntry *find_entry(const std::vector<ApiEntry> &manifest,
                           std::string_view name) {
  for (const ApiEntry &entry : manifest)
    if (entry.name == name)
      return &entry;
  return nullptr;
}

// True for a doc-block line, but never for the class/alias/field blocks
// (those belong to the otter.doc usertype, not a dotted function).
bool is_function_doc_line(std::string_view line) {
  if (!starts_with(line, "---"))
    return false;
  return !starts_with(line, "---@class") && !starts_with(line, "---@alias") &&
         !starts_with(line, "---@field");
}

// Returns the [begin, end) range of the `---` lines directly above `fn`.
std::size_t doc_block_begin(const std::vector<std::string> &lines,
                            std::size_t fn) {
  std::size_t begin = fn;
  while (begin > 0 && is_function_doc_line(lines[begin - 1]))
    --begin;
  return begin;
}

} // namespace

std::vector<Canonical_param> canonical_params(const ApiEntry &entry) {
  std::vector<Canonical_param> out;
  const std::vector<std::string> tokens = split_top_level(entry.params, ',');
  for (std::size_t i = 0; i < tokens.size(); ++i)
    out.push_back(parse_param(tokens[i], i));
  return out;
}

std::string canonical_returns(const ApiEntry &entry) {
  const std::string r = trim(entry.returns);
  // A row with no return annotates nothing; `nil` is the manifest's spelling
  // for the same thing (the history mutators).
  if (r.empty() || r == "nil")
    return {};
  if (r == "bool")
    return "boolean";
  if (r == "doc")
    return "otter.doc?"; // nil-able: nil when no document has focus
  if (r == "string|nil" || r == "name|nil" || r == "server|nil")
    return "string?";
  if (r == "id|nil")
    return "integer?";
  // Structured rows, unions, table/string[], `number`/`integer` (spelled
  // explicitly by the manifest) pass through: their spelling is already
  // canonical LuaLS.
  return r;
}

std::vector<Lua_declaration> parse_lua_declarations(std::string_view text) {
  std::vector<Lua_declaration> out;
  std::vector<std::string> lines;
  std::string current;
  for (const char c : text) {
    if (c == '\n') {
      lines.push_back(current);
      current.clear();
    } else if (c != '\r') {
      current.push_back(c);
    }
  }
  if (!current.empty())
    lines.push_back(current);

  static const std::string prefix = "function otter.";
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string &line = lines[i];
    if (!starts_with(line, prefix))
      continue;
    const auto open = line.find('(', prefix.size());
    const auto close = line.rfind(") end");
    if (open == std::string::npos || close == std::string::npos || close < open)
      continue;
    Lua_declaration decl;
    decl.name = line.substr(prefix.size(), open - prefix.size());
    decl.params = split_top_level(
        std::string_view(line).substr(open + 1, close - open - 1), ',');

    const std::size_t begin = doc_block_begin(lines, i);
    for (std::size_t j = begin; j < i; ++j) {
      const std::string &doc = lines[j];
      if (starts_with(doc, "---@param")) {
        const std::string payload = param_payload(doc);
        const std::string name = first_type_token(payload);
        std::string rest = payload.substr(name.size()); // " <type><prose>"
        const auto prose = rest.find(" --");
        if (prose != std::string::npos)
          rest = rest.substr(0, prose);
        decl.param_types.push_back(trim(rest));
      } else if (starts_with(doc, "---@return")) {
        decl.return_types.push_back(first_type_token(return_payload(doc)));
      }
    }
    out.push_back(std::move(decl));
  }
  return out;
}

std::string rewrite_lua_types(std::string_view text,
                              const std::vector<ApiEntry> &manifest) {
  std::vector<std::string> lines;
  std::string current;
  bool trailing_newline = false;
  for (const char c : text) {
    if (c == '\n') {
      lines.push_back(current);
      current.clear();
      trailing_newline = true;
    } else {
      current.push_back(c);
      trailing_newline = false;
    }
  }
  if (!current.empty())
    lines.push_back(current);

  static const std::string prefix = "function otter.";
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string &line = lines[i];
    if (!starts_with(line, prefix))
      continue;
    const auto open = line.find('(', prefix.size());
    const auto close = line.rfind(") end");
    if (open == std::string::npos || close == std::string::npos || close < open)
      continue;
    const std::string name = line.substr(prefix.size(), open - prefix.size());
    const ApiEntry *entry = find_entry(manifest, name);
    if (entry == nullptr)
      continue; // not a manifest row: leave the hand-written line alone

    const std::size_t begin = doc_block_begin(lines, i);
    std::vector<std::size_t> param_lines;
    std::vector<std::size_t> return_lines;
    for (std::size_t j = begin; j < i; ++j) {
      if (starts_with(lines[j], "---@param"))
        param_lines.push_back(j);
      else if (starts_with(lines[j], "---@return"))
        return_lines.push_back(j);
    }

    const std::vector<Canonical_param> params = canonical_params(*entry);
    if (params.size() != param_lines.size())
      throw std::runtime_error("otter.lua/manifest param-count mismatch at '" +
                               name + "': file " +
                               std::to_string(param_lines.size()) +
                               ", manifest " + std::to_string(params.size()));

    // Rewrite each ---@param in place, keeping its trailing prose verbatim.
    for (std::size_t k = 0; k < params.size(); ++k) {
      lines[param_lines[k]] = "---@param " + params[k].name + " " +
                              params[k].type +
                              param_prose(lines[param_lines[k]]);
    }
    // Rewrite the declaration's parameter names. Done BEFORE any annotation
    // erase below so the function line's index is still stable.
    std::string signature;
    for (std::size_t k = 0; k < params.size(); ++k) {
      if (k != 0)
        signature += ", ";
      signature += params[k].name;
    }
    lines[i] = prefix + name + "(" + signature + ") end";

    // Rewrite the first ---@return type, keeping its name/description tail
    // (and any continuation line) verbatim; a row without a return drops the
    // annotation line(s) entirely. Erasing from the highest index keeps the
    // remaining indices valid.
    const std::string returns = canonical_returns(*entry);
    if (!return_lines.empty()) {
      if (!returns.empty())
        lines[return_lines[0]] =
            "---@return " + returns + return_rest(lines[return_lines[0]]);
      const std::size_t keep = returns.empty() ? 0 : 1;
      for (std::size_t k = return_lines.size(); k-- > keep;)
        lines.erase(lines.begin() + return_lines[k]);
    } else if (!returns.empty()) {
      // No existing annotation: insert before the function line (the loop
      // re-visits the shifted line harmlessly, the rewrite is idempotent).
      lines.insert(lines.begin() + i, "---@return " + returns);
    }
  }

  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i != 0)
      out.push_back('\n');
    out += lines[i];
  }
  if (trailing_newline)
    out.push_back('\n');
  return out;
}

std::string normalize_lua_type(std::string_view type) {
  // Both spellings describe the same Lua value domain; fold to one token so
  // the parity test compares semantics, not style.
  std::string out(type);
  static const std::string number = "number";
  for (std::size_t at = out.find(number); at != std::string::npos;
       at = out.find(number, at + number.size() - 1))
    out.replace(at, number.size(), "integer");
  return out;
}

} // namespace otter::script
