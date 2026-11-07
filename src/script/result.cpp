#include "script/result.h"

namespace otter::script {

std::string message(const Error &error) {
  if (error.rollback.empty())
    return error.detail;
  return error.detail + "\nrollback: " + error.rollback;
}

} // namespace otter::script
