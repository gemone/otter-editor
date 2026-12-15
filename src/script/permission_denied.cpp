#include "script/permission_denied.h"

#include <utility>

namespace otter::script {

std::string permission_denied_message(std::string_view owner,
                                      Permission permission,
                                      std::string_view action) {
  std::string message = "permission denied: ";
  message.append(action);
  message.append(" requires '");
  message.append(permission_name(permission));
  message.append("' (owner '");
  message.append(owner);
  message.append("'; declare it in manifest permissions or -- @permissions:)");
  return message;
}

Permission_denied::Permission_denied(std::string owner, Permission permission,
                                     std::string action)
    : std::runtime_error(
          permission_denied_message(owner, permission, action)),
      owner_(std::move(owner)), permission_(permission),
      action_(std::move(action)) {}

} // namespace otter::script
