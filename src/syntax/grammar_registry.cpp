// Statically linked grammars (default mode): the grammar sources compile
// into the binary and register here by direct symbol reference. The
// dynamic-loading path in Grammar::load remains available either way.

#include "syntax/syntax.h"

namespace otter::syntax {

#if defined(OTTER_STATIC_GRAMMARS)

extern "C" const TSLanguage *tree_sitter_c(void);
extern "C" const TSLanguage *tree_sitter_cpp(void);
extern "C" const TSLanguage *tree_sitter_lua(void);

const TSLanguage *builtin_grammar(std::string_view name) {
  if (name == "c")
    return tree_sitter_c();
  if (name == "cpp")
    return tree_sitter_cpp();
  if (name == "lua")
    return tree_sitter_lua();
  return nullptr;
}

#else

const TSLanguage *builtin_grammar(std::string_view) { return nullptr; }

#endif

} // namespace otter::syntax
