# SPDX-License-Identifier: GPL-3.0-or-later
"""Compress the page for the firmware image.

First the comments and the indentation go: they are for whoever reads
index.html, and they are an eighth of the compressed page. Nothing is renamed
or joined, and every line break in the script stays, so an error in a
browser's console still shows readable code. Text inside strings, template
literals and regular expressions is left exactly as written.

What stands between "serial>" and "<serial" comments is for a build that can
read a serial UPS (CONFIG_UPSA_SERIAL_EXPERIMENTAL, --serial here). Every
other build leaves it out.

Then gzip, best compression, no name or timestamp in the header, so the same
page always builds the same bytes."""
import gzip
import re
import sys

LICENCE = "<!-- SPDX-License-Identifier: GPL-3.0-or-later -->"
# A "/" after one of these starts a regular expression, not a division.
RE_AFTER = set("(,=:[!&|?{};+-*%~^<>\n")
RE_WORDS = {"return", "typeof", "case", "in", "of", "delete", "void", "throw", "new", "else", "do"}


def _lines(text):
    return "\n".join(x for x in (ln.strip() for ln in text.split("\n")) if x)


def strip_css(css):
    # A string or url() that holds "/*" would be cut: refuse it at build time.
    if re.search(r"""(["'])[^"'\n]*/\*[^"'\n]*\1""", css):
        raise ValueError("a CSS string holds /*: gzip_page.py would cut it")
    return _lines(re.sub(r"/\*.*?\*/", " ", css, flags=re.S))


def strip_js(js):
    out = []            # finished pieces: (text, may be trimmed)
    code = []           # code since the last string, comment or template
    stack = []          # "{" depth of each open ${ } in a template literal
    depth = 0
    i, n = 0, len(js)

    def flush():
        if code:
            out.append(("".join(code), True))
            code.clear()

    def before():
        """The last code written, spaces apart: what decides "/"."""
        text = "".join(code)
        if not text.strip(" \t") and out:
            return out[-1][0].rstrip(" \t") if out[-1][1] else "x"
        return text.rstrip(" \t")

    def template(j):
        """From just inside a template literal to its end or its next ${."""
        while j < n:
            if js[j] == "\\":
                j += 2
            elif js[j] == "`":
                return j + 1, False
            elif js.startswith("${", j):
                return j + 2, True
            else:
                j += 1
        raise ValueError("a template literal never ends")

    while i < n:
        c = js[i]
        if c in "\"'":
            j = i + 1
            while js[j] != c:
                if js[j] == "\n":
                    raise ValueError("a string runs past its line: " + js[i:i + 60])
                j += 2 if js[j] == "\\" else 1
            flush()
            out.append((js[i:j + 1], False))
            i = j + 1
        elif c == "`" or (c == "}" and stack and depth == stack[-1]):
            if c == "}":
                stack.pop()
            j, opened = template(i + 1)
            if opened:
                stack.append(depth)
            flush()
            out.append((js[i:j], False))
            i = j
            if opened:                      # what follows ${ is code
                code.append("")
        elif js.startswith("//", i):
            j = js.find("\n", i)
            i = n if j < 0 else j
        elif js.startswith("/*", i):
            j = js.index("*/", i) + 2
            code.append("\n" if "\n" in js[i:j] else " ")
            i = j
        elif c == "/":
            b = before()
            word = re.search(r"[A-Za-z_$][\w$]*$", b)
            opened = bool(out) and not b and not out[-1][1]
            if not b or opened or b[-1] in RE_AFTER or (word and word.group() in RE_WORDS):
                j, cls = i + 1, False
                while js[j] != "/" or cls:
                    if js[j] == "\n":
                        raise ValueError("a regular expression runs past its line: " + js[i:i + 60])
                    if js[j] == "[":
                        cls = True
                    elif js[j] == "]":
                        cls = False
                    j += 2 if js[j] == "\\" else 1
                flush()
                out.append((js[i:j + 1], False))
                i = j + 1
            else:
                code.append(c)
                i += 1
        else:
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
            code.append(c)
            i += 1
    flush()
    if stack or depth:
        raise ValueError("the script's braces do not balance")
    # Only white space that touches a line break in code goes.
    text = "".join(re.sub(r"[ \t]*\n[ \t\n]*", "\n", t) if trim else t for t, trim in out)
    return text.strip()


def strip_html(html):
    if "<pre" in html and re.search(r"<pre[^>]*>[^<]*\n", html):
        raise ValueError("a <pre> with text of its own: gzip_page.py would re-indent it")
    return _lines(re.sub(r"<!--.*?-->", "", html, flags=re.S))


def drop_serial(page):
    page, n = re.subn(r"/\*serial>\*/.*?/\*<serial\*/|<!--serial>-->.*?<!--<serial-->", "", page, flags=re.S)
    if re.search(r"serial>(\*/|-->)|(/\*|<!--)<serial", page):
        raise ValueError("a serial> or <serial mark has no partner")
    return page


def strip_page(page, serial=False):
    if not serial:
        page = drop_serial(page)
    parts = re.split(r"(<style>.*?</style>|<script>.*?</script>)", page, flags=re.S)
    done = []
    for p in parts:
        if p.startswith("<style>"):
            done.append("<style>\n" + strip_css(p[7:-8]) + "\n</style>")
        elif p.startswith("<script>"):
            done.append("<script>\n" + strip_js(p[8:-9]) + "\n</script>")
        else:
            done.append(strip_html(p))
    head, rest = "\n".join(done).split("\n", 1)     # the doctype stays first
    return head + "\n" + LICENCE + "\n" + rest + "\n"


def main():
    src, dst = sys.argv[1], sys.argv[2]
    with open(src, encoding="utf-8") as f:
        page = f.read()
    with open(dst, "wb") as f:
        f.write(gzip.compress(strip_page(page, "--serial" in sys.argv[3:]).encode(), compresslevel=9, mtime=0))


if __name__ == "__main__":
    main()
