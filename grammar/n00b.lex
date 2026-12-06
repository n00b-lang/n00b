@lex-region("#[", "#]", "#")
@lex-comment("#")
@lex-comment("//")
@lex-comment("/", "/", fill("*"))
@lex-string-escapes("n00b",
		    escapes("abfnrtv0"),
		    escapes('\\'),
		    escapes('"'),
		    escapes("'"),
		    escape_literal("«"),
		    escape_literal("»"),
		    escape_literal("["),
		    escape_digits("x", "0123456789abcdefABCDEF", "2"),
		    escape_digits("u", "0123456789abcdefABCDEF", "4"),
		    escape_digits("U", "0123456789abcdefABCDEF", "8"))
@lex-string('"', '"', escape('\\'), use_escapes("n00b"), as("STRING_LIT"))
@lex-string("'", "'", escape('\\'), use_escapes("n00b"), scalar, as("CHAR_LIT"))
@lex-sigil("'", before_string, unless_closed, as("TYPE_VAR"),
	   attach_after("]", "}", ")", "STRING_LIT", "INT_LIT",
			"HEX_LIT", "FLOAT_LIT", "EMBED", "true", "false",
			"True", "False", "nil"))
@lex-number(digits("0123456789"),
	    sep("_"),
	    point("leading", "trailing"),
	    exp("eE"),
	    sign("-"),
	    sign_not_after("IDENTIFIER", "INT_LIT", "HEX_LIT", "FLOAT_LIT",
			   "STRING_LIT", "CHAR_LIT", "EMBED", "TYPE_VAR",
			   "true", "false", "True", "False", "nil", ")", "]",
			   "}", "!"),
	    int("INT_LIT"),
	    float("FLOAT_LIT"))
@lex-number(prefix("0x"), digits("0123456789abcdefABCDEF"), sep("_"),
	    int("HEX_LIT"))
@lex-soft-keywords("i", "u", "bits", "call", "handler", "setup",
                   "layout", "align", "step", "out", "inline", "typeof",
                   "typespec",
                   "as", "thread",
                   "litmod", "modify", "consume", "where",
                   "from", "all", "struct", "object", "view",
                   "fn", "function", "not", "null", "None",
                   "elseif", "effect", "handled_by", "mark",
                   "cleared_by", "rejected_by", "carries",
                   "rejects", "scope", "open", "has", "is", "default",
                   "wrapper", "wrap", "required", "requires", "field",
                   "config", "init", "before", "after", "inner",
                   "finalize", "on", "wrappers")
@lex-ident-profile("n00b-identifiers",
		   normalize("nfc"),
		   mixed_scripts("diagnose"),
		   confusables("allow"),
		   emoji("reject"))
@lex-ident(as("IDENTIFIER"), profile("n00b-identifiers"))
@lex-fence("[", "]",
	   fill("-"),
	   pad("required"),
	   bidi("warn"),
	   as("EMBED"))
@lex-layout(indent("INDENT", "DEDENT"), newline("NEWLINE", "each"),
	    tabs("reject"), mixed_indent("reject"), brackets("()[]"),
	    bracket_newlines("keep"), dedent_newline("emit"))
@lex-fallback("reject", recover)
@lex-bidi("reject")
@lex-recover("STRING_LIT", as("STRING_LIT"), sync('"', "\n"), consume)
@lex-recover("CHAR_LIT", as("CHAR_LIT"), sync("'", "\n"), consume)
@lex-recover("INT_LIT", as("INT_LIT"))
@lex-recover("FLOAT_LIT", as("FLOAT_LIT"))
@lex-recover("HEX_LIT", as("HEX_LIT"))
@lex-recover("IDENTIFIER", as("IDENTIFIER"))
