// The structured permission failure (phase 20): thrown by
// ScriptEngine::require_permission and surfaced through sol as a script
// error. The fields let a caller distinguish "missing capability" from a
// generic handler failure; what() is the complete remediation message.
#pragma once

#include "script/permissions.h"

#include <stdexcept>
#include <string>
#include <string_view>

namespace otter::script {

class Permission_denied : public std::runtime_error {
public:
  Permission_denied(std::string owner, Permission permission,
                    std::string action);

  [[nodiscard]] const std::string &owner() const { return owner_; }
  [[nodiscard]] Permission permission() const { return permission_; }
  [[nodiscard]] const std::string &action() const { return action_; }

private:
  std::string owner_;
  Permission permission_;
  std::string action_;
};

// "permission denied: <action> requires '<name>' (owner '<id>'; declare it
// in manifest permissions or -- @permissions:)".
std::string permission_denied_message(std::string_view owner,
                                      Permission permission,
                                      std::string_view action);

} // namespace otter::script
