#!/usr/bin/env python3
import argparse
import dataclasses
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
WIDTH = 79
MAX_DEPTH = 4
HEADER = ";; -*- lexical-binding: t; -*-\n\n"
FEATURE = "n00b-mode-grammar"
WORD = re.compile(r"[^\W\d]\w*")

BNF_TOKEN = re.compile(r"""\s*(?:
      (?P<define>::=)
    | (?P<rule><[^>\s]+>)
    | %"(?P<dq>(?:[^"\\]|\\.)*)"
    | %'(?P<sq>(?:[^'\\]|\\.)*)'
    | %(?P<bare>[A-Za-z_][A-Za-z0-9_]*)
    | (?P<annot>@[\w-]+(?:\((?:"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*'|[^)"'])*\))?)
    | (?P<punct>[()|?*+])
    )""", re.X)
LEX_TOKEN = re.compile(r"""\s*(?:
      "(?P<dq>(?:[^"\\]|\\.)*)"
    | '(?P<sq>(?:[^'\\]|\\.)*)'
    | (?P<word>@?[A-Za-z_][\w-]*)
    | (?P<punct>[(),])
    )""", re.X)
ANNOT = re.compile(r"@([\w-]+)(?:\((.*)\))?$", re.S)
STRING_ARG = re.compile(r'"((?:[^"\\]|\\.)*)"')
ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "0": "\0"}


class GrammarError(Exception):
    pass


class Sym(str):
    pass


@dataclasses.dataclass
class Item:
    kind: str
    value: object
    post: str = ""


@dataclasses.dataclass
class Annotation:
    name: str
    strings: list
    refs: list


@dataclasses.dataclass
class Production:
    rule: str
    annotations: list
    items: list


@dataclasses.dataclass
class Call:
    name: str
    args: list

    def texts(self):
        return [arg for arg in self.args if isinstance(arg, str)]

    def calls(self, name):
        return [arg for arg in self.args if isinstance(arg, Call) and arg.name == name]

    def option(self, name, default=None):
        found = self.calls(name)
        return found[0].texts()[0] if found and found[0].texts() else default

    def flag(self, name):
        return bool(self.calls(name))


def unescape(text):
    return re.sub(r"\\(.)", lambda m: ESCAPES.get(m.group(1), m.group(1)), text, flags=re.S)


def tokens(pattern, text):
    pos, found = 0, []
    while text[pos:].strip():
        match = pattern.match(text, pos)
        if not match:
            raise GrammarError(f"cannot read grammar near {text[pos:pos + 40].strip()!r}")
        found.append((match.lastgroup, match.group(match.lastgroup)))
        pos = match.end()
    return found


def statements(text):
    current = []
    for line in text.splitlines():
        if line[:1] in ("<", "@") and current:
            yield " ".join(current)
            current = []
        if line.strip():
            current.append(line)
    if current:
        yield " ".join(current)


def annotation(text):
    match = ANNOT.match(text)
    args = match.group(2) or ""
    return Annotation(match.group(1), [unescape(s) for s in STRING_ARG.findall(args)],
                      [int(n) for n in re.findall(r"\$(\d+)", args)])


def parse_alternatives(found, i):
    alternatives, sequence = [], []
    while i < len(found) and found[i] != ("punct", ")"):
        kind, value = found[i]
        i += 1
        if (kind, value) == ("punct", "|"):
            alternatives.append(sequence)
            sequence = []
            continue
        if (kind, value) == ("punct", "("):
            inner, i = parse_alternatives(found, i)
            if i >= len(found):
                raise GrammarError("unclosed group in grammar")
            i += 1
            sequence.append(Item("group", inner))
        elif kind == "punct":
            if not sequence or sequence[-1].post:
                raise GrammarError(f"misplaced {value!r} in grammar")
            sequence[-1].post = value
        elif kind == "rule":
            sequence.append(Item("rule", value[1:-1]))
        elif kind in ("dq", "sq"):
            sequence.append(Item("term", unescape(value)))
        elif kind == "bare":
            sequence.append(Item("class" if value.isupper() else "term", value))
        else:
            raise GrammarError(f"unexpected {value!r} in grammar")
    alternatives.append(sequence)
    return alternatives, i


def read_bnf(path):
    productions, directives = [], []
    for statement in statements(path.read_text(encoding="utf-8")):
        found = tokens(BNF_TOKEN, statement)
        if found[0][0] == "annot":
            directives.extend(annotation(value) for _, value in found)
            continue
        if found[0][0] != "rule":
            raise GrammarError(f"expected a rule name in {statement[:40]!r}")
        j, annotations = 1, []
        while j < len(found) and found[j][0] == "annot":
            annotations.append(annotation(found[j][1]))
            j += 1
        if j >= len(found) or found[j][0] != "define":
            raise GrammarError(f"expected ::= in {statement[:40]!r}")
        alternatives, end = parse_alternatives(found, j + 1)
        if end != len(found):
            raise GrammarError(f"unmatched ) in {statement[:40]!r}")
        productions.extend(Production(found[0][1][1:-1], annotations, items)
                           for items in alternatives)
    return productions, directives


def parse_call(found, i):
    name = found[i][1]
    i += 1
    args = []
    if i < len(found) and found[i] == ("punct", "("):
        i += 1
        while found[i] != ("punct", ")"):
            kind, value = found[i]
            if kind == "word":
                arg, i = parse_call(found, i)
            elif kind in ("dq", "sq"):
                arg, i = unescape(value), i + 1
            else:
                raise GrammarError(f"unexpected {value!r} in {name}")
            args.append(arg)
            if found[i] == ("punct", ","):
                i += 1
        i += 1
    return Call(name, args), i


def read_lex(path):
    found = tokens(LEX_TOKEN, path.read_text(encoding="utf-8"))
    directives, i = [], 0
    while i < len(found):
        if found[i][0] != "word" or not found[i][1].startswith("@"):
            raise GrammarError(f"expected a directive in {path}, found {found[i][1]!r}")
        directive, i = parse_call(found, i)
        directives.append(directive)
    return directives


def unsupported(directive):
    raise GrammarError(f"@{directive.name} has a shape n00b-mode does not handle yet: "
                       f"{directive.args!r}")


def walk(items):
    for item in items:
        yield item
        if item.kind == "group":
            for alternative in item.value:
                yield from walk(alternative)


def plist(**fields):
    out = []
    for key, value in fields.items():
        out.append(Sym(":" + key))
        out.append(Sym("t" if value is True else "nil") if isinstance(value, bool) else value)
    return out


def fence(directive, syntax):
    texts = directive.texts()
    fill = directive.option("fill")
    if len(texts) != 2 or not all(texts) or not fill or len(fill) != 1:
        unsupported(directive)
    return plist(open=texts[0], fill=fill, close=texts[1],
                 pad=directive.option("pad") == "required", syntax=Sym(syntax))


def any_set(chars):
    if "-" in chars or "]" in chars or "^" in chars:
        raise GrammarError(f"escape digits {chars!r} need special handling")
    return [Sym("any"), chars]


def char_literal_rx(quote, escape, escapes):
    digits = [[Sym("seq"), call.texts()[0], [Sym("="), int(call.texts()[2]), any_set(call.texts()[1])]]
              for call in escapes.calls("escape_digits")] if escapes else []
    escaped = [Sym("or"), *digits, Sym("anychar")]
    body = [Sym("or"), [Sym("seq"), escape, escaped], [Sym("not"), [Sym("any"), escape, quote, "\n"]]]
    return [Sym("seq"), quote, body, quote]


def lex_data(directives):
    line_comments, fences, strings, soft = [], [], [], []
    escapes, char_literal, ident, layout = {}, Sym("nil"), None, None
    scalar = None
    for directive in directives:
        name = directive.name[1:]
        texts = directive.texts()
        if name == "lex-comment":
            if len(texts) == 1 and not directive.calls("fill"):
                if not 1 <= len(texts[0]) <= 2:
                    unsupported(directive)
                line_comments.append(texts[0])
            else:
                fences.append(fence(directive, "comment"))
        elif name == "lex-fence":
            fences.append(fence(directive, "string"))
        elif name == "lex-string":
            escape = directive.option("escape")
            if len(texts) != 2 or texts[0] != texts[1] or len(texts[0]) != 1 or \
                    not escape or len(escape) != 1:
                unsupported(directive)
            is_scalar = directive.flag("scalar")
            if is_scalar:
                if scalar:
                    unsupported(directive)
                scalar = (texts[0], escape, directive.option("use_escapes"))
            strings.append(plist(quote=texts[0], escape=escape, scalar=is_scalar))
        elif name == "lex-string-escapes":
            escapes[texts[0]] = directive
        elif name == "lex-soft-keywords":
            soft.extend(texts)
        elif name == "lex-ident":
            ident = directive.option("as")
        elif name == "lex-layout":
            layout = directive
    if scalar:
        char_literal = char_literal_rx(scalar[0], scalar[1], escapes.get(scalar[2]))
    if not ident:
        raise GrammarError("the lexer has no @lex-ident")
    if not line_comments:
        raise GrammarError("the lexer has no line comment")
    brackets = layout.option("brackets", "") if layout else ""
    if len(brackets) % 2:
        unsupported(layout)
    indent = layout.calls("indent")[0].texts() if layout and layout.calls("indent") else []
    newline = layout.calls("newline")[0].texts()[:1] if layout and layout.calls("newline") else []
    if len(indent) not in (0, 2):
        unsupported(layout)
    return {
        "line_comments": line_comments,
        "fences": fences,
        "strings": strings,
        "char_literal": char_literal,
        "soft": soft,
        "ident": ident,
        "brackets": [brackets[i:i + 2] for i in range(0, len(brackets), 2)],
        "tabs": not (layout and layout.option("tabs") == "reject"),
        "layout_tokens": set(indent + newline),
        "opening_tokens": set(indent[:1] + newline),
        "closing_tokens": set(indent[1:] + newline),
    }


def is_word(text):
    return bool(WORD.fullmatch(text)) and bool(text.strip("_"))


def literal_words(by_rule):
    found, seen = set(), set()
    stack = [rule for rule in by_rule if rule.endswith("-lit")]
    while stack:
        rule = stack.pop()
        if rule in seen:
            continue
        seen.add(rule)
        for production in by_rule[rule]:
            if len(production.items) != 1:
                continue
            item = production.items[0]
            if item.kind == "term" and is_word(item.value):
                found.add(item.value)
            elif item.kind == "rule" and item.value in by_rule:
                stack.append(item.value)
    return found


def words_before_words(productions, layout_tokens):
    follows = {}

    def precedes_word(item):
        if item is None or item.post in ("?", "*") or item.kind in ("rule", "group"):
            return True
        if item.kind == "class":
            return item.value not in layout_tokens
        return is_word(item.value)

    def visit(sequence):
        for i, item in enumerate(sequence):
            if item.kind == "group":
                for alternative in item.value:
                    visit(alternative)
            elif item.kind == "term" and is_word(item.value):
                following = sequence[i + 1] if i + 1 < len(sequence) else None
                follows.setdefault(item.value, set()).add(precedes_word(following))

    for production in productions:
        visit(production.items)
    return {word for word, kinds in follows.items() if True in kinds}


def item_nullable(item, nullable):
    if item.post in ("?", "*"):
        return True
    if item.kind == "rule":
        return item.value in nullable
    if item.kind == "group":
        return any(all(item_nullable(i, nullable) for i in alt) for alt in item.value)
    return False


def nullable_rules(by_rule):
    nullable, changed = set(), True
    while changed:
        changed = False
        for rule, productions in by_rule.items():
            if rule not in nullable and any(all(item_nullable(i, nullable) for i in p.items)
                                            for p in productions):
                nullable.add(rule)
                changed = True
    return nullable


def occurrences(productions):
    found = []

    def visit(sequence, parent):
        for i, item in enumerate(sequence):
            context = (sequence, i, parent)
            found.append((item, context))
            if item.kind == "group":
                for alternative in item.value:
                    visit(alternative, ("group", context))

    for production in productions:
        visit(production.items, ("rule", production.rule))
    return found


def breaking_rules(by_rule, nullable, breaks):
    found, changed = set(), True
    while changed:
        changed = False
        for rule, productions in by_rule.items():
            if rule not in found and any(starts_with_break(p.items, nullable, breaks, found)
                                         for p in productions):
                found.add(rule)
                changed = True
    return found


def is_break(item, nullable, breaks, breaking):
    if item.kind in ("term", "class"):
        return item.value in breaks
    if item.kind == "rule":
        return item.value in breaking
    return any(starts_with_break(alt, nullable, breaks, breaking) for alt in item.value)


def starts_with_break(sequence, nullable, breaks, breaking):
    for item in sequence:
        if is_break(item, nullable, breaks, breaking):
            return True
        if not item_nullable(item, nullable):
            return False
    return False


def followed(context, analysis, continued):
    sequence, index, parent = context
    nullable, breaks, breaking = analysis
    for item in sequence[index + 1:]:
        if is_break(item, nullable, breaks, breaking):
            return False
        if not item_nullable(item, nullable):
            return True
    if parent[0] == "rule":
        return continued[parent[1]]
    return followed(parent[1], analysis, continued)


def reversed_items(items):
    return [Item("group", [reversed_items(alt) for alt in item.value], item.post)
            if item.kind == "group" else item for item in reversed(items)]


def reversed_grammar(productions):
    flipped = [Production(p.rule, p.annotations, reversed_items(p.items)) for p in productions]
    by_rule = {}
    for production in flipped:
        by_rule.setdefault(production.rule, []).append(production)
    return flipped, by_rule


def continuers(productions, by_rule, breaks, excluded):
    nullable = nullable_rules(by_rule)
    analysis = (nullable, breaks, breaking_rules(by_rule, nullable, breaks))
    found = occurrences(productions)
    uses = {}
    for item, context in found:
        if item.kind in ("rule", "term"):
            uses.setdefault((item.kind, item.value), []).append(context)
    continued = {rule: True for rule in by_rule}
    changed = True
    while changed:
        changed = False
        for rule in by_rule:
            contexts = uses.get(("rule", rule), [])
            if continued[rule] and not (contexts and all(followed(c, analysis, continued)
                                                         for c in contexts)):
                continued[rule] = False
                changed = True
    return sorted((term for (kind, term), contexts in uses.items()
                   if kind == "term" and term not in excluded and
                   all(followed(c, analysis, continued) for c in contexts)),
                  key=lambda term: (-len(term), term))


def simplify(form):
    if not isinstance(form, list) or form[:1] not in ([Sym("seq")], [Sym("or")]):
        return form
    head, parts = form[0], []
    for part in form[1:]:
        for piece in (part[1:] if isinstance(part, list) and part[:1] == [head] else [part]):
            if head == "seq" or piece not in parts:
                parts.append(piece)
    return parts[0] if len(parts) == 1 else [head, *parts]


def item_rx(item, by_rule, ident, depth):
    if item.kind == "term":
        body = [Sym("n00b-word" if is_word(item.value) else "n00b-punct"), item.value]
    elif item.kind == "class":
        if item.value != ident:
            return None
        body = [Sym("n00b-word"), Sym("n00b-ident")]
    elif item.kind == "rule":
        if depth >= MAX_DEPTH or item.value not in by_rule:
            return None
        body = alternatives_rx([p.items for p in by_rule[item.value]], by_rule, ident, depth + 1)
    else:
        body = alternatives_rx(item.value, by_rule, ident, depth + 1)
    if body is None:
        return None
    if item.post:
        return [Sym(item.post), body]
    return body


def alternatives_rx(alternatives, by_rule, ident, depth):
    forms = []
    for sequence in alternatives:
        parts = [item_rx(item, by_rule, ident, depth) for item in sequence]
        if None in parts or not parts:
            return None
        forms.append(simplify([Sym("seq"), *parts]))
    return simplify([Sym("or"), *forms])


def definitions(productions, by_rule, ident):
    found = {}
    for production in productions:
        for note in production.annotations:
            if not note.refs or not (note.name == "type" or
                                     (note.name == "declares" and note.strings == ["function"])):
                continue
            k = note.refs[0]
            items = production.items
            if k >= len(items) or items[k].kind != "class" or items[k].value != ident or items[k].post:
                continue
            prefix = [item_rx(item, by_rule, ident, 0) for item in items[:k]]
            if None in prefix or not prefix:
                continue
            scopes = [s.strings[0] for s in production.annotations
                      if s.name == "scope" and s.strings and s.refs == [k]]
            kind = scopes[0] if scopes else ("function" if note.name == "declares" else "type")
            forms = found.setdefault(kind.capitalize(), [])
            form = simplify([Sym("seq"), *prefix])
            if form not in forms:
                forms.append(form)
    return [[kind, simplify([Sym("or"), *forms])] for kind, forms in found.items()]


def edge_term(items, index):
    if not items:
        return None
    item = items[index]
    return item.value if item.kind == "term" and not item.post else None


def block_data(by_rule):
    if "block-start" not in by_rule or "block-end" not in by_rule:
        raise GrammarError("the grammar has no <block-start> or <block-end>")
    openers = [edge_term(p.items, 0) for p in by_rule["block-start"]]
    closers = [edge_term(p.items, -1) for p in by_rule["block-end"]]
    braces = [o + c for o, c in zip(openers, closers)
              if o and c and len(o) == 1 and len(c) == 1]
    return braces, sorted({o for o in openers if o})


def grammar_data(bnf_path, lex_path=None):
    productions, directives = read_bnf(bnf_path)
    if lex_path is None:
        named = [d.strings[0] for d in directives if d.name == "lexer" and d.strings]
        if not named:
            raise GrammarError(f"{bnf_path} does not name its lexer")
        lex_path = bnf_path.parent / named[0]
    lex = lex_data(read_lex(lex_path))
    by_rule = {}
    for production in productions:
        by_rule.setdefault(production.rule, []).append(production)
    terms = {item.value for p in productions for item in walk(p.items) if item.kind == "term"}
    words = {term for term in terms if is_word(term)}
    constants = literal_words(by_rule)
    soft = set(lex["soft"]) & words - constants
    leading = words_before_words(productions, lex["layout_tokens"])
    punctuation = "".join(sorted({c for t in terms if not is_word(t) for c in t if c != "_"}))
    braces, block_openers = block_data(by_rule)
    ends = {s for d in directives if d.name == "statement_end" for s in d.strings}
    excluded = set(block_openers) | set(lex["soft"]) | {"_"}
    return [
        ("n00b-mode--keywords", sorted(words - soft - constants)),
        ("n00b-mode--soft-keywords", sorted(soft & leading)),
        ("n00b-mode--constants", sorted(constants)),
        ("n00b-mode--punctuation", punctuation),
        ("n00b-mode--line-comments", lex["line_comments"]),
        ("n00b-mode--strings", lex["strings"]),
        ("n00b-mode--char-literal", lex["char_literal"]),
        ("n00b-mode--fences", lex["fences"]),
        ("n00b-mode--brackets", lex["brackets"]),
        ("n00b-mode--braces", braces),
        ("n00b-mode--block-openers", block_openers),
        ("n00b-mode--continuers",
         continuers(productions, by_rule,
                    ends | lex["closing_tokens"] | {pair[1] for pair in braces}, excluded)),
        ("n00b-mode--leaders",
         continuers(*reversed_grammar(productions),
                    ends | lex["opening_tokens"] | {pair[0] for pair in braces}, excluded)),
        ("n00b-mode--indent-tabs", Sym("t" if lex["tabs"] else "nil")),
        ("n00b-mode--definitions", definitions(productions, by_rule, lex["ident"])),
    ]


def flat(value):
    if isinstance(value, Sym):
        return str(value)
    if isinstance(value, str):
        escaped = value.replace("\\", "\\\\").replace('"', '\\"')
        return '"' + escaped.replace("\n", "\\n").replace("\t", "\\t") + '"'
    if isinstance(value, int):
        return str(value)
    return "(" + " ".join(flat(item) for item in value) + ")"


def pretty(value, column):
    text = flat(value)
    if column + len(text) <= WIDTH or not isinstance(value, list) or not value:
        return text
    if isinstance(value[0], Sym) and len(value) > 1:
        lead, items = "(" + value[0] + " ", value[1:]
    else:
        lead, items = "(", value
    inner = column + len(lead)
    packed = all(not isinstance(item, list) for item in items)
    lines, current = [], ""
    for item in items:
        piece = flat(item)
        if packed and (not current or inner + len(current) + 1 + len(piece) <= WIDTH):
            current = f"{current} {piece}" if current else piece
            continue
        if current:
            lines.append(current)
        current = piece if packed else pretty(item, inner)
    lines.append(current)
    return lead + ("\n" + " " * inner).join(lines) + ")"


def defconst(name, value):
    if isinstance(value, list):
        return f"(defconst {name}\n  '{pretty(value, 3)})"
    return f"(defconst {name}\n  {flat(value)})"


def render(data):
    forms = [defconst(name, value) for name, value in data]
    return HEADER + "\n\n".join(forms) + f"\n\n(provide '{FEATURE})\n"


def main(argv):
    parser = argparse.ArgumentParser(description=f"generate {FEATURE}.el from the n00b grammar")
    parser.add_argument("--grammar", type=pathlib.Path, default=ROOT / "grammar" / "n00b.bnf")
    parser.add_argument("--lexer", type=pathlib.Path)
    parser.add_argument("--output", type=pathlib.Path, default=HERE / f"{FEATURE}.el")
    parser.add_argument("--check", action="store_true",
                        help="fail if the output is missing or out of date")
    args = parser.parse_args(argv)
    try:
        text = render(grammar_data(args.grammar, args.lexer))
    except GrammarError as err:
        print(f"gen_n00b_mode: {err}", file=sys.stderr)
        return 1
    if args.check:
        current = args.output.read_text(encoding="utf-8") if args.output.exists() else None
        if current != text:
            print(f"{args.output} is out of date; run {pathlib.Path(__file__).name}",
                  file=sys.stderr)
            return 1
        return 0
    args.output.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
