; Otter's Lua highlights: repo-owned (the shipped package query colors with
; captures the theme has no style for and carries #eq?/#match? predicates the
; engine does not evaluate — a predicate-bearing pattern here would color every
; candidate, so this file stays predicate-free and keeps its captures inside
; the editor's capture map: keyword/string/comment/number/function/constant/
; operator, with dotted names resolving through the theme's prefix fallback).

; Keywords (every anonymous keyword node, all statements covered)
[
  "and"
  "do"
  "else"
  "elseif"
  "end"
  "for"
  "function"
  "goto"
  "if"
  "in"
  "local"
  "not"
  "or"
  "repeat"
  "return"
  "then"
  "until"
  "while"
] @keyword

; break is a named node in this grammar (not an anonymous token).
(break_statement) @keyword

; nil / true / false and varargs: the constant family.
(nil) @constant
(false) @constant
(true) @constant
(vararg_expression) @constant

; Function declarations, function-valued fields and assignments: the name
; colors as a function.
(function_declaration
  name: [
    (identifier) @function
    (dot_index_expression field: (identifier) @function)
    (method_index_expression method: (identifier) @function)
  ])

(assignment_statement
  (variable_list
    .
    name: [
      (identifier) @function
      (dot_index_expression field: (identifier) @function)
    ])
  (expression_list
    .
    value: (function_definition)))

(table_constructor
  (field
    name: (identifier) @function
    value: (function_definition)))

; Calls: the called name, dotted or method, colors as a function.
(function_call
  name: [
    (identifier) @function
    (dot_index_expression field: (identifier) @function)
    (method_index_expression method: (identifier) @function)
  ])

; Operators.
(binary_expression operator: _ @operator)
(unary_expression operator: _ @operator)
"=" @operator

; Literals and comments.
(comment) @comment
(number) @number
(string) @string
