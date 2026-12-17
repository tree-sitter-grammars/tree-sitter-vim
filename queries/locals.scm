; Scopes
[
  (script_file)
  (function_definition)
  (lambda_expression)
] @local.scope

; Definitions
(function_declaration
  name: (identifier) @local.definition.function)

(function_declaration
  name: (scoped_identifier
    (identifier) @local.definition.function))

(parameters
  (identifier) @local.definition.parameter)

(default_parameter
  name: (identifier) @local.definition.parameter)

(lambda_expression
  (identifier) @local.definition.parameter)

(let_statement
  left: [
    (identifier)
    (scoped_identifier)
  ] @local.definition.var)

(let_statement
  left: (list
    [
      (identifier)
      (scoped_identifier)
    ] @local.definition.var))

(for_loop
  variable: [
    (identifier)
    (scoped_identifier)
  ] @local.definition.var)

(for_loop
  variable: (list
    [
      (identifier)
      (scoped_identifier)
    ] @local.definition.var))

; References
(identifier) @local.reference
