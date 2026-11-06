#include "lsp/features.h"

#include <utility>

namespace otter::lsp {

namespace {

Position json_position(const nlohmann::json &node) {
  Position pos;
  if (!node.is_object())
    return pos;
  pos.line = node.value("line", 0u);
  pos.character = node.value("character", 0u);
  return pos;
}

// LSP text fields are strings or MarkupContent objects (and completion
// documentation may also be a MarkedString).
std::string json_text(const nlohmann::json &node) {
  if (node.is_string())
    return node.get<std::string>();
  if (node.is_object()) {
    const auto value = node.find("value");
    if (value != node.end() && value->is_string())
      return value->get<std::string>();
  }
  return {};
}

} // namespace

std::vector<CompletionItem>
parse_completion_items(const nlohmann::json &result) {
  const nlohmann::json *list = &result;
  if (result.is_object()) {
    const auto items = result.find("items");
    if (items != result.end())
      list = &*items;
  }
  std::vector<CompletionItem> out;
  if (!list->is_array())
    return out;
  constexpr std::size_t kMaxItems = 200;
  for (const auto &node : *list) {
    if (!node.is_object())
      continue;
    CompletionItem item;
    item.label = node.value("label", std::string{});
    if (const auto detail = node.find("detail"); detail != node.end())
      item.detail = json_text(*detail);
    if (const auto doc = node.find("documentation"); doc != node.end())
      item.documentation = json_text(*doc);
    item.kind = node.value("kind", 0);
    item.insert_text_format = node.value("insertTextFormat", 1);
    if (const auto insert = node.find("insertText"); insert != node.end())
      item.insert_text = json_text(*insert);
    if (item.insert_text.empty())
      item.insert_text = item.label;
    if (item.insert_text_format == 2)
      item.insert_text = snippet_to_plain(item.insert_text);
    out.push_back(std::move(item));
    if (out.size() >= kMaxItems)
      break;
  }
  return out;
}

bool first_location(const nlohmann::json &result, std::string &uri,
                    Position &start, Position &end) {
  const nlohmann::json *node = nullptr;
  if (result.is_array() && !result.empty())
    node = &result.front();
  else if (result.is_object())
    node = &result;
  if (node == nullptr || !node->is_object())
    return false;
  if (const auto target = node->find("uri");
      target != node->end() && target->is_string())
    uri = target->get<std::string>();
  else if (const auto target = node->find("targetUri");
           target != node->end() && target->is_string())
    uri = target->get<std::string>();
  else
    return false;
  const nlohmann::json *range = nullptr;
  if (const auto selection = node->find("targetSelectionRange");
      selection != node->end())
    range = &*selection;
  else if (const auto plain = node->find("range"); plain != node->end())
    range = &*plain;
  if (range == nullptr || !range->is_object())
    return false;
  if (const auto s = range->find("start"); s != range->end())
    start = json_position(*s);
  if (const auto e = range->find("end"); e != range->end())
    end = json_position(*e);
  return true;
}

std::string hover_text(const nlohmann::json &contents) {
  if (contents.is_string())
    return contents.get<std::string>();
  if (contents.is_object())
    return json_text(contents);
  if (contents.is_array()) {
    std::string out;
    for (const auto &part : contents) {
      const std::string text = json_text(part);
      if (text.empty())
        continue;
      if (!out.empty())
        out += '\n';
      out += text;
    }
    return out;
  }
  return {};
}

} // namespace otter::lsp
