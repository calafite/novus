(string) @string
(pair key: (string) @property)
(escape_sequence) @string.escape
(number) @number
[(true) (false)] @constant.builtin
(null) @constant.builtin
(comment) @comment
["{" "}" "[" "]" ":" ","] @punctuation.delimiter
((string) @keyword.special (#eq? @keyword.special "\"special\""))
((string) @type (#match? @type "^\"[A-Z]"))
((string) @constant (#any-of? @constant "\"yes\"" "\"no\""))
((string) @function.method (#not-eq? @function.method "\"x\"") (#match? @function.method "fn\"$"))
