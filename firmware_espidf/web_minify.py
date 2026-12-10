"""Conservative, dependency-free minifier for the embedded setup web UI (used by gen_web_assets.py).

It only removes what cannot change behaviour or rendering:

* HTML: comments, indentation and line breaks. Runs of whitespace collapse to one space, and
  whitespace-only text between two tags is dropped only when one of them is a block-level or
  document-structure tag (so the space between two inline elements survives). <pre>, <textarea>,
  <script> and <style> contents are never treated as HTML text. Attribute values are untouched,
  except that whitespace between attributes, and inside class="...", is collapsed.
* Inline JavaScript: comments, indentation, blank lines, and spaces next to , ; { } ( ) [ ] = :
  Line breaks stay (so automatic semicolon insertion works as before). Strings, template literals
  and regular expression literals are copied verbatim.
* Inline CSS: comments and whitespace around punctuation (strings are copied verbatim).

main.css itself is minified at the source, by `tailwindcss --minify` (see tailwind_devel.sh).
"""
import re

# Tags next to which whitespace-only text is not rendered (block-level, table, head/document structure).
_BLOCK_TAGS = frozenset("""
html head body title meta link script style base noscript template
div p h1 h2 h3 h4 h5 h6 ul ol li dl dt dd table thead tbody tfoot tr td th caption colgroup col
form fieldset legend section article aside header footer nav main address blockquote figure figcaption
hr br option optgroup select details summary
""".split())

_RAW_TEXT_TAGS = ("script", "style", "pre", "textarea")

_TOKEN = re.compile(
    r"""
    (?P<comment><!--.*?-->)
  | (?P<raw><(?P<rawname>script|style|pre|textarea)\b(?:"[^"]*"|'[^']*'|[^'">])*>.*?</(?P=rawname)\s*>)
  | (?P<tag></?[a-zA-Z][^\s>/]*(?:"[^"]*"|'[^']*'|[^'">])*>)
  | (?P<decl><![^>]*>)
  | (?P<text>[^<]+|<)
    """,
    re.S | re.I | re.X,
)

_ATTR_WS = re.compile(r"""("[^"]*"|'[^']*')|\s+""")
_CLASS_ATTR = re.compile(r"""(\bclass\s*=\s*)(?:"([^"]*)"|'([^']*)')""", re.I)
_TAG_NAME = re.compile(r"</?([a-zA-Z][^\s>/]*)")


def _tag_name(tag):
    return _TAG_NAME.match(tag).group(1).lower()


def _minify_tag(tag):
    # Collapse whitespace between attributes (outside quoted values); "<a  b = 'x'>" keeps its spaces
    # around "=" since that is legal and rare; only runs of whitespace shrink.
    tag = _ATTR_WS.sub(lambda m: m.group(1) or " ", tag)
    tag = re.sub(r"\s+(/?>)$", r"\1", tag)

    def cls(m):
        q = '"' if m.group(2) is not None else "'"
        value = m.group(2) if m.group(2) is not None else m.group(3)
        return m.group(1) + q + " ".join(value.split()) + q

    return _CLASS_ATTR.sub(cls, tag)


def minify_html(html):
    # (kind, text, tag name or None)
    tokens = []
    for m in _TOKEN.finditer(html):
        kind = m.lastgroup
        if kind == "rawname":
            kind = "raw"
        text = m.group(0)
        if m.group("comment") is not None:
            # Keep conditional comments (<!--[if ...]> / <![endif]-->); drop the rest.
            if text.startswith("<!--[") or text.startswith("<!--<!"):
                tokens.append(("decl", text, None))
            continue
        if m.group("raw") is not None:
            name = m.group("rawname").lower()
            head_end = text.index(">") + 1
            close_start = text.lower().rindex("</" + name)
            head, body, tail = text[:head_end], text[head_end:close_start], text[close_start:]
            if name == "script":
                if re.search(r"""\btype\s*=\s*["']?(?!(?:text|application)/(?:javascript|ecmascript)|module)""", head, re.I):
                    pass  # non-JS script (JSON, templates): leave alone
                else:
                    body = minify_js(body)
            elif name == "style":
                body = minify_css(body)
            tokens.append(("tag", _minify_tag(head), name))
            tokens.append(("rawbody", body, None))
            tokens.append(("tag", tail, name))
            if name in ("pre", "textarea"):
                # These are inline-ish, but their contents stay verbatim; neighbours treat them as tags.
                tokens[-3] = ("tag", head, name)
                tokens[-1] = ("tag", tail, name)
            continue
        if m.group("tag") is not None:
            tokens.append(("tag", _minify_tag(text), _tag_name(text)))
        elif m.group("decl") is not None:
            tokens.append(("decl", text, None))
        else:
            tokens.append(("text", text, None))

    out = []
    for i, (kind, text, name) in enumerate(tokens):
        if kind != "text":
            out.append(text)
            continue
        collapsed = re.sub(r"\s+", " ", text)
        prev_block = i == 0 or tokens[i - 1][0] == "decl" or (tokens[i - 1][0] == "tag" and tokens[i - 1][2] in _BLOCK_TAGS)
        next_block = i + 1 == len(tokens) or tokens[i + 1][0] == "decl" or (tokens[i + 1][0] == "tag" and tokens[i + 1][2] in _BLOCK_TAGS)
        if prev_block:
            collapsed = collapsed.lstrip(" ")
        if next_block:
            collapsed = collapsed.rstrip(" ")
        out.append(collapsed)
    return "".join(out)


# ---- JavaScript ----------------------------------------------------------------------------------

_JS_KEYWORDS_BEFORE_REGEX = frozenset(
    "return typeof instanceof in of new delete void throw case do else yield await".split())
_JS_TIGHT = frozenset(",;{}()[]=:")
_JS_WORD = re.compile(r"[A-Za-z_$][\w$]*")


def _skip_string(src, i):
    """src[i] is a quote; return the index just past the closing quote."""
    q = src[i]
    i += 1
    while i < len(src):
        c = src[i]
        if c == "\\":
            i += 2
        elif c == q or c == "\n":
            return i + 1
        else:
            i += 1
    return i


def _skip_template(src, i):
    """src[i] is a backtick; return the index just past the closing one (honours ${ ... } nesting)."""
    i += 1
    while i < len(src):
        c = src[i]
        if c == "\\":
            i += 2
        elif c == "`":
            return i + 1
        elif c == "$" and src[i + 1:i + 2] == "{":
            i += 2
            depth = 1
            while i < len(src) and depth:
                c = src[i]
                if c in "'\"":
                    i = _skip_string(src, i)
                    continue
                if c == "`":
                    i = _skip_template(src, i)
                    continue
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                i += 1
        else:
            i += 1
    return i


def _skip_regex(src, i):
    """src[i] is the opening slash of a regex literal; return the index past its flags."""
    i += 1
    in_class = False
    while i < len(src):
        c = src[i]
        if c == "\\":
            i += 2
            continue
        if c == "[":
            in_class = True
        elif c == "]":
            in_class = False
        elif c == "/" and not in_class:
            i += 1
            while i < len(src) and (src[i].isalnum() or src[i] == "_"):
                i += 1
            return i
        elif c == "\n":
            return i
        i += 1
    return i


def minify_js(src):
    # Pass 1: split into verbatim literals and code, dropping comments.
    parts = []  # (is_literal, text)
    code = []
    last_sig = ""  # last significant (non-space) char of code so far, to tell a regex from a division
    last_word = ""
    i = 0
    n = len(src)

    def flush():
        if code:
            parts.append((False, "".join(code)))
            code.clear()

    while i < n:
        c = src[i]
        if c in "'\"":
            j = _skip_string(src, i)
            flush()
            parts.append((True, src[i:j]))
            last_sig, last_word, i = c, "", j
        elif c == "`":
            j = _skip_template(src, i)
            flush()
            parts.append((True, src[i:j]))
            last_sig, last_word, i = c, "", j
        elif c == "/" and src[i + 1:i + 2] == "/":
            j = src.find("\n", i)
            i = n if j < 0 else j
        elif c == "/" and src[i + 1:i + 2] == "*":
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            code.append("\n" if "\n" in src[i:j] else " ")
            i = j
        elif c == "/" and (last_sig == "" or last_sig in "(,=:[!&|?{};+-*%<>~^" or last_word in _JS_KEYWORDS_BEFORE_REGEX):
            j = _skip_regex(src, i)
            flush()
            parts.append((True, src[i:j]))
            last_sig, last_word, i = "/", "", j
        else:
            if not c.isspace():
                last_sig = c
                m = _JS_WORD.match(src, i) if (c.isalpha() or c in "_$") else None
                if m:
                    last_word = m.group(0)
                    code.append(last_word)
                    last_sig = last_word[-1]
                    i = m.end()
                    continue
                last_word = ""
            code.append(c)
            i += 1
    flush()

    # Pass 2: whitespace in the code parts only; literals stay opaque and line breaks stay line breaks.
    final = []
    for is_literal, text in parts:
        if not is_literal:
            text = re.sub(r"[ \t\r\f\v]+", " ", text)
            text = re.sub(r" ?\n ?", "\n", text)
            text = re.sub(r" ?([,;{}()\[\]=:]) ?", r"\1", text)
        final.append(text)
    s = re.sub(r"\n{2,}", "\n", "".join(final)).strip(" \n")
    return "\n" + s + "\n" if s else ""


# ---- CSS -----------------------------------------------------------------------------------------

def minify_css(src):
    out = []
    i = 0
    n = len(src)
    buf = []

    def flush():
        text = "".join(buf)
        buf.clear()
        text = re.sub(r"\s+", " ", text)
        text = re.sub(r" ?([{};,>]) ?", r"\1", text)
        text = re.sub(r";}", "}", text)
        out.append(text)

    while i < n:
        c = src[i]
        if c in "'\"":
            j = _skip_string(src, i)
            flush()
            out.append(src[i:j])
            i = j
        elif c == "/" and src[i + 1:i + 2] == "*":
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 2
            buf.append(" ")
        else:
            buf.append(c)
            i += 1
    flush()
    return "".join(out).strip()


def embedded_bytes(path):
    """What gen_web_assets.py embeds (before gzip) for the file at `path`: HTML is minified, everything
    else (main.css, already minified at the source) goes in as it is."""
    with open(path, "rb") as f:
        data = f.read()
    if path.endswith((".html", ".htm")):
        return minify_html(data.decode("utf-8")).encode("utf-8")
    return data
