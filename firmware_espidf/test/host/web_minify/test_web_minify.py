"""Tests for web_minify.py. Plain unittest, standard library only (node is used for a parse check if present)."""
import gzip
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from html.parser import HTMLParser

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", ".."))
import web_minify as wm  # noqa: E402

WEB = os.path.join(os.path.dirname(__file__), "..", "..", "..", "web")


class JsTest(unittest.TestCase):
    def test_line_comments_and_indentation_go(self):
        self.assertEqual(wm.minify_js("\n  var a = 1; // note\n  // whole line\n  var b = 2;\n"),
                         "\nvar a=1;\nvar b=2;\n")

    def test_double_slash_in_strings_and_urls_survives(self):
        src = 'var u = "http://x.y/z"; var v = \'//a\'; var w = `//b ${1} // c`; // tail\n'
        out = wm.minify_js(src)
        for kept in ('"http://x.y/z"', "'//a'", "`//b ${1} // c`"):
            self.assertIn(kept, out)
        self.assertNotIn("tail", out)

    def test_block_comment_markers_in_strings_survive(self):
        out = wm.minify_js('var a = "/* not a comment */"; /* real */ var b = \'/*\'; var c = 1;\n')
        self.assertIn('"/* not a comment */"', out)
        self.assertIn("'/*'", out)
        self.assertNotIn("real", out)
        self.assertIn("var c=1;", out)

    def test_regex_literals_survive(self):
        out = wm.minify_js("var r = /https?:\\/\\/[^/ ]+/g; var s = x.replace(/ +\\/\\/ */, '');\n")
        self.assertIn("/https?:\\/\\/[^/ ]+/g", out)
        self.assertIn("/ +\\/\\/ */", out)

    def test_division_is_not_a_regex(self):
        out = wm.minify_js("var a = b / 2; // c\nvar d = e / 3;\n")
        self.assertEqual(out, "\nvar a=b / 2;\nvar d=e / 3;\n")

    def test_line_breaks_stay_so_asi_keeps_working(self):
        out = wm.minify_js("var a = 1\nvar b = 2\nreturn_ = a\n")
        self.assertEqual(out.count("\n"), 4)

    def test_block_comment_with_newline_still_separates(self):
        self.assertIn("\n", wm.minify_js("a = 1 /* x\ny */ b = 2"))

    def test_words_keep_their_space(self):
        out = wm.minify_js("if (a) { return typeof b === 'x' ? new Foo : void 0 } else { var x = 1 }\n")
        self.assertIn("typeof b", out)
        self.assertIn("new Foo", out)
        self.assertIn("return typeof", out)
        self.assertIn("}else{var x=1}", out)

    def test_template_literal_whitespace_is_verbatim(self):
        tpl = "`<td class='a  b'>\n    ${f( x , { a : 1 } )}\n</td>`"
        self.assertIn(tpl, wm.minify_js("s += " + tpl + ";\n"))

    def test_strings_with_escaped_quotes(self):
        self.assertIn(r'"a \" // b"', wm.minify_js('var a = "a \\" // b"; // c\n'))


class CssTest(unittest.TestCase):
    def test_comments_whitespace_and_strings(self):
        out = wm.minify_css('/* c */ a  >  b { color : red ; content : "/* x */  y" ; }\n')
        self.assertEqual(out, 'a>b{color : red;content : "/* x */  y"}')


class HtmlTest(unittest.TestCase):
    def test_comments_removed_conditional_kept(self):
        out = wm.minify_html("<div><!-- gone --><!--[if IE]><p>ie</p><![endif]--></div>")
        self.assertNotIn("gone", out)
        self.assertIn("<!--[if IE]>", out)

    def test_whitespace_between_blocks_is_dropped(self):
        self.assertEqual(wm.minify_html("<div>\n  <p>\n    hi   there\n  </p>\n</div>\n"), "<div><p>hi there</p></div>")

    def test_space_between_inline_elements_survives(self):
        out = wm.minify_html("<p><span>a</span>\n  <span>b</span> <b>c</b>\n<input> <label>d</label></p>")
        self.assertEqual(out, "<p><span>a</span> <span>b</span> <b>c</b> <input> <label>d</label></p>")

    def test_text_space_next_to_inline_tag_survives(self):
        self.assertEqual(wm.minify_html("<p>Hello <b>big</b> world</p>"), "<p>Hello <b>big</b> world</p>")

    def test_pre_and_textarea_are_verbatim(self):
        src = "<div>\n  <pre>\n  a   b\n\n   c  </pre>\n  <textarea>\n x  y \n</textarea>\n</div>"
        out = wm.minify_html(src)
        self.assertIn("<pre>\n  a   b\n\n   c  </pre>", out)
        self.assertIn("<textarea>\n x  y \n</textarea>", out)

    def test_attribute_values_are_untouched(self):
        out = wm.minify_html('<a  title="two   spaces // not a comment"\n   href="http://x/y"  data-x=\'a  b\'>t</a>')
        self.assertIn('title="two   spaces // not a comment"', out)
        self.assertIn('href="http://x/y"', out)
        self.assertIn("data-x='a  b'", out)
        self.assertIn("<a title=", out)

    def test_class_whitespace_collapses(self):
        self.assertIn('class="a b c"', wm.minify_html('<div class="  a\n   b   c ">x</div>'))

    def test_gt_inside_attribute_value(self):
        out = wm.minify_html('<div title="a > b" >  x </div>')
        self.assertIn('title="a > b"', out)

    def test_script_body_minified_and_other_script_types_left_alone(self):
        out = wm.minify_html('<script>\n  var a = 1; // c\n</script><script type="application/json">\n { "a" : 1 }\n</script>')
        self.assertIn("var a=1;", out)
        self.assertIn('{ "a" : 1 }', out)

    def test_script_containing_tag_like_strings(self):
        out = wm.minify_html("<script>\n  var s = '<!-- x -->'; var t = \"</div>\";\n</script>\n<p>a</p>")
        self.assertIn("'<!-- x -->'", out)
        self.assertIn('"</div>"', out)

    def test_idempotent(self):
        with open(os.path.join(WEB, "index.html"), encoding="utf-8") as f:
            once = wm.minify_html(f.read())
        self.assertEqual(wm.minify_html(once), once)


class _Events(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=False)
        self.events = []
        self.scripts = []
        self._in_script = False

    def handle_starttag(self, tag, attrs):
        attrs = tuple((k, " ".join(v.split()) if k == "class" else v) for k, v in attrs)
        self.events.append(("start", tag, attrs))
        self._in_script = tag == "script"

    def handle_endtag(self, tag):
        self.events.append(("end", tag))
        self._in_script = False

    def handle_data(self, data):
        (self.scripts if self._in_script else self.events).append(data if self._in_script else ("text", data))

    def handle_entityref(self, name):
        self.events.append(("text", "&%s;" % name))

    def handle_charref(self, name):
        self.events.append(("text", "&#%s;" % name))


def _structure(html):
    """Elements, attributes and non-blank text, with whitespace normalised; comments ignored."""
    p = _Events()
    p.feed(html)
    out = []
    for e in p.events:
        if e[0] == "text":
            t = re.sub(r"\s+", " ", e[1]).strip()
            if not t:
                continue
            if out and out[-1][0] == "text":
                out[-1] = ("text", out[-1][1] + " " + t)
                continue
            out.append(("text", t))
        else:
            out.append(e)
    return out, p.scripts


class RealPageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with open(os.path.join(WEB, "index.html"), encoding="utf-8") as f:
            cls.src = f.read()
        cls.out = wm.minify_html(cls.src)

    def test_smaller_and_gzips_smaller(self):
        self.assertLess(len(self.out), len(self.src) * 0.85)
        self.assertLess(len(gzip.compress(self.out.encode(), 9)), len(gzip.compress(self.src.encode(), 9)))

    def test_same_elements_attributes_and_text(self):
        # Text nodes may merge once blank text between block tags is gone, so compare with blanks removed.
        a, _ = _structure(self.src)
        b, _ = _structure(self.out)
        self.assertEqual(a, b)
        self.assertNotIn("<!--", self.out)

    def test_inline_scripts_parse_and_keep_their_literals(self):
        _, before = _structure(self.src)
        _, after = _structure(self.out)
        self.assertEqual(len(before), len(after))
        joined = "\n".join(after)
        for literal in ("'/available_networks'", "'/config_data'", "'/status_data'", '"bg-green-100"',
                        "`<td class='px-6 py-3'>${network.rssi}</td>`"):
            self.assertIn(literal, joined)
        node = shutil.which("node")
        if node is None:
            self.skipTest("node not installed: parse check skipped (the transformations are tested above)")
        for script in after:
            with tempfile.TemporaryDirectory() as d:
                path = os.path.join(d, "s.js")
                with open(path, "w", encoding="utf-8") as f:
                    f.write(script)
                r = subprocess.run([node, "--check", path], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)


class EmbeddedBytesTest(unittest.TestCase):
    def test_html_minified_and_css_verbatim(self):
        html = wm.embedded_bytes(os.path.join(WEB, "index.html"))
        css = wm.embedded_bytes(os.path.join(WEB, "static", "main.css"))
        with open(os.path.join(WEB, "index.html"), "rb") as f:
            self.assertLess(len(html), len(f.read()))
        with open(os.path.join(WEB, "static", "main.css"), "rb") as f:
            self.assertEqual(css, f.read())

    def test_committed_css_is_minified(self):
        with open(os.path.join(WEB, "static", "main.css"), encoding="utf-8") as f:
            css = f.read()
        self.assertLess(css.count("\n"), 20, "regenerate main.css with tailwind_devel.sh (it passes --minify)")


if __name__ == "__main__":
    unittest.main()
