// Key-sequence aliases: names that stand for keys or whole sequences
// ("CS" -> ctrl-s). Expansions are resolved at alias() time — the stored
// form is an already-expanded KeySequence, so runtime lookups are one hash
// find with zero recursion.

#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "key/key.h"

namespace otter::key::alias {

enum class Error_code {
  name_too_short,
  reserved_name,
  duplicate,
  invalid_expansion,
};

struct Error {
  Error_code code = Error_code::name_too_short;
  std::string name;
  key::Parse_error parse; // valid when code == invalid_expansion
};

template <class T> using Result = std::expected<T, Error>;

std::string message(const Error &error);

class Name_registry {
public:
  // Define `name` as `expansion` (parsed with parse_seq, which may
  // reference existing aliases — forward references fail). Names must be
  // more than one character (single chars are plain keys) and may not be
  // the reserved words "leader" and "_self". Duplicate names fail unless
  // override is set. Because storage is expanded at definition time,
  // cycles cannot form and later redefinitions never rewrite earlier
  // expansions.
  [[nodiscard]] Result<void> alias(std::string_view name,
                                   std::string_view expansion,
                                   bool override = false);
  bool unalias(std::string_view name);

  // The expanded sequence, or nullopt when the name is not an alias.
  std::optional<KeySequence> resolve(std::string_view name) const;

  std::vector<std::pair<std::string, KeySequence>> list() const;
  std::size_t size() const { return aliases_.size(); }

private:
  std::unordered_map<std::string, KeySequence> aliases_;
};

} // namespace otter::key::alias
