;; -*- lexical-binding: t; -*-

(defconst n00b-mode--keywords
  '("alias" "and" "assert" "break" "bring" "callback" "case" "cast" "const"
    "continue" "elif" "else" "enum" "export" "fail" "flagset" "for"
    "forbids_effect" "func" "has_effect" "if" "import" "in" "let" "may_carry"
    "may_effect" "may_lend" "may_read" "may_write" "new" "or" "package" "pass"
    "private" "record" "ref" "require" "return" "switch" "to" "trait" "try"
    "type" "typecase" "unsafe_cast" "until" "var" "variant" "when" "while"
    "with"))

(defconst n00b-mode--soft-keywords
  '("all" "as" "call" "carries" "consume" "default" "effect" "elseif" "fn"
    "from" "function" "handler" "has" "inline" "is" "litmod" "mark" "modify"
    "not" "object" "open" "out" "rejects" "setup" "step" "struct" "thread"
    "view" "where"))

(defconst n00b-mode--constants
  '("False" "None" "True" "false" "nil" "null" "true"))

(defconst n00b-mode--punctuation
  "!%&()*+,-./:;<=>?[]^{|}~")

(defconst n00b-mode--line-comments
  '("#" "//"))

(defconst n00b-mode--strings
  '((:quote "\"" :escape "\\" :scalar nil) (:quote "'" :escape "\\" :scalar t)))

(defconst n00b-mode--char-literal
  '(seq "'"
        (or (seq "\\"
                 (or (seq "x" (= 2 (any "0123456789abcdefABCDEF")))
                     (seq "u" (= 4 (any "0123456789abcdefABCDEF")))
                     (seq "U" (= 8 (any "0123456789abcdefABCDEF")))
                     anychar))
            (not (any "\\" "'" "\n")))
        "'"))

(defconst n00b-mode--fences
  '((:open "/" :fill "*" :close "/" :pad nil :syntax comment)
    (:open "[" :fill "-" :close "]" :pad t :syntax string)))

(defconst n00b-mode--brackets
  '("()" "[]"))

(defconst n00b-mode--braces
  '("{}"))

(defconst n00b-mode--block-openers
  '(":" "{"))

(defconst n00b-mode--continuers
  '("forbids_effect" "unsafe_cast" "has_effect" "may_effect" "may_carry"
    "may_write" "callback" "may_lend" "may_read" "typecase" "flagset" "private"
    "require" "variant" "assert" "export" "import" "record" "switch" "alias"
    "bring" "const" "trait" "until" "while" "case" "cast" "elif" "else" "enum"
    "fail" "func" "type" "when" "with" "<<=" ">>=" "and" "for" "let" "new"
    "ref" "try" "var" "!=" "%=" "&&" "&=" "**" "*=" "+=" "-=" "->" "/=" "<<"
    "<=" "==" ">=" ">>" "^=" "if" "in" "or" "to" "|=" "||" "%" "&" "(" "*" "+"
    "-" "." "/" "<" "=" ">" "[" "^" "|" "~"))

(defconst n00b-mode--leaders
  '("until" "<<=" ">>=" "and" "!=" "%=" "&&" "&=" "**" "*=" "+=" "-=" "/=" "<<"
    "<=" "==" ">=" ">>" "^=" "in" "or" "to" "|=" "||" "%" "&" ")" "*" "." "/"
    "<" "=" ">" "?" "]" "^" "|"))

(defconst n00b-mode--indent-tabs
  nil)

(defconst n00b-mode--definitions
  '(("Type"
     (or (seq (n00b-word "alias") (n00b-word "type"))
         (n00b-word "alias")
         (seq (n00b-word "private")
              (or (seq (n00b-word "alias") (n00b-word "type"))
                  (n00b-word "alias")))
         (seq (? (n00b-word "private")) (n00b-word "type"))))
    ("Function"
     (or (n00b-word "func")
         (n00b-word "fn")
         (n00b-word "function")
         (seq (n00b-word "private")
              (or (n00b-word "func") (n00b-word "fn") (n00b-word "function")))
         (seq (n00b-word "inline")
              (or (n00b-word "func") (n00b-word "fn") (n00b-word "function")))
         (seq (n00b-word "private")
              (n00b-word "inline")
              (or (n00b-word "func") (n00b-word "fn") (n00b-word "function")))
         (seq (or (n00b-word n00b-ident)
                  (n00b-word "record")
                  (n00b-word "struct")
                  (n00b-word "nil")
                  (n00b-word "null")
                  (n00b-word "None"))
              (n00b-word "litmod"))))
    ("Enum"
     (seq (? (n00b-word "private")) (? (n00b-word "open")) (n00b-word "enum")))
    ("Flagset" (seq (? (n00b-word "private")) (n00b-word "flagset")))
    ("Record"
     (seq (? (n00b-word "private"))
          (or (n00b-word "record") (n00b-word "struct"))))
    ("Object" (seq (? (n00b-word "private")) (n00b-word "object")))
    ("Variant" (seq (? (n00b-word "private")) (n00b-word "variant")))
    ("Trait" (seq (? (n00b-word "private")) (n00b-word "trait")))
    ("Callback" (seq (? (n00b-word "private")) (n00b-word "callback")))))

(provide 'n00b-mode-grammar)
