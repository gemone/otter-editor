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

std::vector<Ref_location> parse_references(const nlohmann::json &result) {
  std::vector<Ref_location> out;
  if (!result.is_array())
    return out;
  for (const auto &node : result) {
    if (!node.is_object())
      continue;
    const auto uri = node.find("uri");
    if (uri == node.end() || !uri->is_string())
      continue;
    Ref_location ref;
    ref.uri = uri->get<std::string>();
    if (ref.uri.empty())
      continue;
    if (const auto range = node.find("range");
        range != node.end() && range->is_object()) {
      if (const auto s = range->find("start"); s != range->end())
        ref.start = json_position(*s);
      if (const auto e = range->find("end"); e != range->end())
        ref.end = json_position(*e);
    }
    out.push_back(std::move(ref));
  }
  return out;
}

namespace {

void append_text_edits(const nlohmann::json &list, File_edits &file) {
  if (!list.is_array())
    return;
  for (const auto &node : list) {
    if (!node.is_object())
      continue;
    File_edits::Edit edit;
    if (const auto range = node.find("range");
        range != node.end() && range->is_object()) {
      if (const auto s = range->find("start"); s != range->end())
        edit.start = json_position(*s);
      if (const auto e = range->find("end"); e != range->end())
        edit.end = json_position(*e);
    }
    if (const auto text = node.find("newText"); text != node.end())
      edit.new_text = json_text(*text);
    file.edits.push_back(std::move(edit));
  }
}

} // namespace

std::vector<File_edits> parse_workspace_edit(const nlohmann::json &result) {
  std::vector<File_edits> out;
  if (!result.is_object())
    return out;
  const auto find_or_add = [&out](const std::string &uri) -> File_edits & {
    for (auto &file : out)
      if (file.uri == uri)
        return file;
    out.push_back(File_edits{});
    out.back().uri = uri;
    return out.back();
  };
  if (const auto changes = result.find("changes");
      changes != result.end() && changes->is_object()) {
    for (auto it = changes->begin(); it != changes->end(); ++it)
      append_text_edits(it.value(), find_or_add(it.key()));
  }
  if (const auto docs = result.find("documentChanges");
      docs != result.end() && docs->is_array()) {
    for (const auto &node : *docs) {
      if (!node.is_object())
        continue;
      const auto doc = node.find("textDocument");
      if (doc == node.end() || !doc->is_object())
        continue; // CreateFile/RenameFile/DeleteFile: no text to edit
      const auto uri = doc->find("uri");
      if (uri == doc->end() || !uri->is_string())
        continue;
      if (const auto edits = node.find("edits"); edits != node.end())
        append_text_edits(*edits, find_or_add(uri->get<std::string>()));
    }
  }
  return out;
}

std::vector<File_edits::Edit> parse_text_edits(const nlohmann::json &result) {
  File_edits file;
  append_text_edits(result, file);
  return std::move(file.edits);
}

std::vector<Code_action> parse_code_actions(const nlohmann::json &result) {
  std::vector<Code_action> out;
  if (!result.is_array())
    return out;
  constexpr std::size_t kMaxActions = 64;
  for (const auto &node : result) {
    if (!node.is_object())
      continue;
    if (out.size() >= kMaxActions)
      break;
    // LSP spells a disabled action `{reason: string}`; older/nonstandard
    // servers send a bool. Either form is skipped, and neither may throw.
    if (const auto disabled = node.find("disabled"); disabled != node.end()) {
      if (disabled->is_boolean() && disabled->get<bool>())
        continue;
      if (disabled->is_object())
        continue;
    }
    Code_action action;
    if (const auto title = node.find("title");
        title != node.end() && title->is_string())
      action.title = title->get<std::string>();
    if (action.title.empty())
      continue;
    if (const auto kind = node.find("kind");
        kind != node.end() && kind->is_string())
      action.kind = kind->get<std::string>();
    if (const auto edit = node.find("edit"); edit != node.end())
      action.edit = parse_workspace_edit(*edit);
    if (const auto command = node.find("command"); command != node.end()) {
      if (command->is_string()) {
        // A bare Command[] entry: the id is the whole payload and its
        // arguments live on the row itself.
        action.command = command->get<std::string>();
        if (const auto args = node.find("arguments");
            args != node.end() && args->is_array())
          action.arguments = args->dump();
      } else if (command->is_object()) {
        if (const auto id = command->find("command");
            id != command->end() && id->is_string())
          action.command = id->get<std::string>();
        if (const auto args = command->find("arguments");
            args != command->end() && args->is_array())
          action.arguments = args->dump();
      }
    }
    if (action.edit.empty() && action.command.empty())
      continue; // nothing to run: never show a dead row
    out.push_back(std::move(action));
  }
  return out;
}

std::string signature_help_text(const nlohmann::json &result) {
  if (!result.is_object())
    return {};
  const auto signatures = result.find("signatures");
  if (signatures == result.end() || !signatures->is_array() ||
      signatures->empty())
    return {};
  const auto read_index = [](const nlohmann::json &node,
                             const char *key) -> std::size_t {
    const auto value = node.find(key);
    if (value == node.end() || !value->is_number_integer())
      return 0;
    const long long index = value->get<long long>();
    return index > 0 ? static_cast<std::size_t>(index) : 0;
  };
  std::size_t active = read_index(result, "activeSignature");
  if (active >= signatures->size())
    active = 0;
  const nlohmann::json &signature = (*signatures)[active];
  if (!signature.is_object())
    return {};
  std::string label;
  if (const auto text = signature.find("label");
      text != signature.end() && text->is_string())
    label = text->get<std::string>();
  if (label.empty())
    return {};
  // The response-level activeParameter wins over the signature's own one.
  std::size_t active_parameter = read_index(result, "activeParameter");
  if (result.find("activeParameter") == result.end())
    active_parameter = read_index(signature, "activeParameter");
  std::string text = label;
  const auto parameters = signature.find("parameters");
  if (parameters == signature.end() || !parameters->is_array() ||
      parameters->empty())
    return text;
  text += "\n  ";
  for (std::size_t i = 0; i < parameters->size(); ++i) {
    const nlohmann::json &parameter = (*parameters)[i];
    std::string parameter_label;
    if (parameter.is_object()) {
      const auto value = parameter.find("label");
      if (value != parameter.end()) {
        if (value->is_string()) {
          parameter_label = value->get<std::string>();
        } else if (value->is_array() && value->size() == 2 &&
                   (*value)[0].is_number_integer() &&
                   (*value)[1].is_number_integer()) {
          // [start, end] offsets into the signature label.
          const long long begin_value = (*value)[0].get<long long>();
          const long long end_value = (*value)[1].get<long long>();
          if (begin_value >= 0 && end_value > begin_value &&
              static_cast<std::size_t>(end_value) <= label.size()) {
            parameter_label =
                label.substr(static_cast<std::size_t>(begin_value),
                             static_cast<std::size_t>(end_value - begin_value));
          }
        }
      }
    }
    if (parameter_label.empty())
      parameter_label = "?";
    if (i != 0)
      text += ", ";
    if (i == active_parameter)
      text += "[" + parameter_label + "]";
    else
      text += parameter_label;
  }
  return text;
}

} // namespace otter::lsp
