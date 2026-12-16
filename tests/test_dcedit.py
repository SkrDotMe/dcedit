#!/usr/bin/env python3
"""Tests for dcedit: runs it in tmux, sends keys and checks the screen and the
files.  Usage: test_dcedit.py ./dcedit-debug"""
import os, random, shutil, signal, subprocess, sys, tempfile, time

BIN = os.path.abspath(sys.argv[1])
TMP = tempfile.mkdtemp(prefix="dcedit-test-")
SOCK = "dcedit-test-%d" % os.getpid()
count = 0


def tmux(*a, **k):
    return subprocess.run(["tmux", "-L", SOCK, "-f", "/dev/null", *a], capture_output=True, **k)


class Ed:
    def __init__(self, *args, w=80, h=24, env="", pre=""):
        self.log = os.path.join(TMP, "stderr")
        open(self.log, "w").close()
        cmd = "%s env XDG_CONFIG_HOME=%s/cfg HOME=%s LANG=C.UTF-8 %s %s %s 2>%s; echo EXIT=$?; sleep 60" % (
            pre, TMP, TMP, env, BIN, " ".join(args), self.log)
        tmux("kill-server")
        r = tmux("new-session", "-d", "-x", str(w), "-y", str(h), "-c", TMP, cmd)
        assert r.returncode == 0, r.stderr
        tmux("set", "-g", "status", "off")
        tmux("set", "-sg", "escape-time", "0")
        tmux("resize-window", "-x", str(w), "-y", str(h))
        self.wait("F1=Help", "EXIT=", "Esc", "Line:")

    def keys(self, *k):
        for x in k:
            tmux("send-keys", x)
            if x == "Escape":
                time.sleep(0.2)
        return self

    def text(self, s):
        tmux("send-keys", "-l", s)
        return self

    def raw(self, b):
        tmux("send-keys", "-H", *["%02x" % c for c in b])
        return self

    def paste(self, s):
        p = os.path.join(TMP, "pastebuf")
        with open(p, "w") as f:
            f.write(s)
        tmux("load-buffer", p)
        tmux("paste-buffer", "-p")
        return self

    def mouse(self, x, y, b=0, up=True):
        self.raw(b"\x1b[<%d;%d;%dM" % (b, x + 1, y + 1))
        if up:
            self.raw(b"\x1b[<%d;%d;%dm" % (b, x + 1, y + 1))
        return self

    def screen(self):
        time.sleep(0.12)
        return tmux("capture-pane", "-p").stdout.decode("utf-8", "replace")

    def wait(self, *any_of, t=8):
        end = time.time() + t
        while time.time() < end:
            s = self.screen()
            if any(a in s for a in any_of):
                return s
        raise AssertionError("did not see %r:\n%s\n%s" % (any_of, s, open(self.log).read()[:3000]))

    def cursor(self):
        time.sleep(0.12)
        return tuple(map(int, tmux("display", "-p", "#{cursor_x},#{cursor_y}").stdout.split(b",")))

    def quit(self, *k):
        self.keys("C-q", *k)
        s = self.wait("EXIT=")
        assert "EXIT=0" in s, s + open(self.log).read()[:3000]


def path(name, data=None):
    p = os.path.join(TMP, name)
    if data is not None:
        with open(p, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode())
    return p


def read(name):
    with open(os.path.join(TMP, name), "rb") as f:
        return f.read()


def eq(a, b):
    assert a == b, "\n got %r\nwant %r" % (a[:600], b[:600])


# ---- tests ----

def test_type_and_save_as():
    e = Ed()
    assert "Untitled" in e.screen()
    e.text("Hei maailma äöå €").keys("Enter").text("toinen").keys("C-s")
    e.wait("Save As")
    e.text("uusi.txt").keys("Enter")
    e.wait("Saved uusi.txt")
    eq(read("uusi.txt"), "Hei maailma äöå €\ntoinen".encode())
    e.quit()


def test_layout():
    path("a.txt", "abc\n")
    s = Ed("a.txt").screen().split("\n")
    assert s[0].startswith("  File  Edit  Search  View  Options  Help"), s[0]
    assert s[1][0] == "┌" and s[1][79] == "┐" and " a.txt " in s[1]
    assert s[2].startswith("│abc") and s[2][79] == "↑"
    assert s[22][0] == "└" and "Line:1  Col:1" in s[23]


def test_unchanged_bytes():
    random.seed(1)
    cases = {"nofinal": b"a\nb", "final": b"a\nb\n", "empty": b"", "crlf": b"a\r\nb\r\n", "mixed": b"a\r\nb\nc\r\n",
             "latin1": "p\u00e4\u00e4\nyö\n".encode("latin-1"), "bin": bytes(random.randrange(256) for _ in range(5000)),
             "bad": "ä\n".encode() + b"\xff\xfe x\n", "nul": b"a\0b\n\x1b[31m\n"}
    for n, d in cases.items():
        path(n, d)
        e = Ed(n)
        e.text("x").keys("BSpace", "C-s")
        e.wait("Saved")
        eq(read(n), d)
        e.quit()


def test_latin1():
    path("l1", "yö\n".encode("latin-1"))
    e = Ed("l1")
    s = e.screen()
    assert "│yö" in s and "Latin-1" in s
    e.text("Ä").keys("C-s")
    e.wait("Saved")
    eq(read("l1"), "Äyö\n".encode("latin-1"))
    e.text("€").keys("C-s")
    e.wait("Save it as UTF-8?")
    e.keys("Enter")
    e.wait("Saved")
    eq(read("l1"), "Ä€yö\n".encode())
    e.quit()


def test_undo_redo():
    path("u", "one two\nthree\n")
    e = Ed("u")
    e.keys("End").text("abc def").keys("Enter").text("x").keys("C-k").keys("C-a", "Delete")
    assert "one" not in e.screen()
    for _ in range(8):
        e.keys("C-z")
    s = e.screen()
    assert "│one two  " in s and "│three" in s and " u *" not in s, s
    for _ in range(8):
        e.keys("C-y")
    assert "one" not in e.screen()
    for _ in range(8):
        e.keys("C-z")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("u"), b"one two\nthree\n")
    e.quit()


def test_select_cut_paste():
    path("s", "alpha beta\ngamma\n")
    e = Ed("s")
    e.keys("S-Right", "S-Right", "C-x", "End", "C-v", "C-s")
    e.wait("Saved")
    eq(read("s"), b"pha betaal\ngamma\n")
    e.keys("C-Home", "S-Down", "C-c", "C-End", "C-v", "C-s")
    e.wait("Saved")
    eq(read("s"), b"pha betaal\ngamma\npha betaal\n")
    e.quit()


def test_mark_mode():
    path("m", "alpha beta\n")
    e = Ed("m")
    e.keys("F8", "Right", "Right", "Right", "C-x", "C-s")
    e.wait("Saved")
    eq(read("m"), b"ha beta\n")
    e.quit()


def test_bracketed_paste():
    path("p", "    x\n")
    e = Ed("p")
    e.keys("End").paste("\n  a\n    b\n").keys("C-s")
    e.wait("Saved")
    eq(read("p"), b"    x\n  a\n    b\n\n")
    e.quit()


def test_autoindent():
    path("i", "    x\n")
    e = Ed("i")
    e.keys("End", "Enter").text("y").keys("C-s")
    e.wait("Saved")
    eq(read("i"), b"    x\n    y\n")
    e.quit()


def test_split_and_join_long_lines():
    a, b, c = "a" * 300, "b" * 300, "c" * 300
    path("lo", "\n".join((a, b, c)) + "\n")
    e = Ed("lo")
    e.keys("Right", "Right", "Enter", "Down", "S-Down", "Delete", "C-s")
    e.wait("Saved")
    eq(read("lo"), ("aa\n" + a[2:] + "\n" + c + "\n").encode())
    e.quit()


def test_indent_block():
    path("b", "a\n\nb\nc\n")
    e = Ed("b")
    e.keys("S-Down", "S-Down", "S-Down", "Tab", "C-s")
    e.wait("Saved")
    eq(read("b"), b"\ta\n\n\tb\nc\n")
    e.keys("BTab", "C-s")
    time.sleep(0.2)
    e.wait("Saved")
    eq(read("b"), b"a\n\nb\nc\n")
    e.quit()


def test_find():
    path("f", "Yksi\nÄITI ja äiti\nkaksi\n")
    e = Ed("f")
    e.keys("C-f").text("äiti").keys("Enter")
    assert "Line:2  Col:5" in e.screen()
    e.keys("F3")
    assert "Line:2  Col:13" in e.screen()
    e.keys("F3")
    s = e.screen()
    assert "Line:2  Col:5" in s and "Continued" in s
    e.keys("C-f").text("puuttuu").keys("Enter")
    e.wait("Not found: puuttuu")
    e.quit()


def test_replace():
    path("r", "cat Cat concat\ncat\n")
    e = Ed("r")
    e.keys("C-r").text("cat").keys("Tab").text("dog").keys("M-a")
    e.wait("4 replaced")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("r"), b"dog dog condog\ndog\n")
    e.keys("C-z", "C-s")
    time.sleep(0.2)
    e.wait("Saved")
    eq(read("r"), b"cat Cat concat\ncat\n")
    e.keys("C-Home", "C-r").text("cat").keys("Tab").text("ab").keys("Enter")
    e.wait("Replace this one?")
    e.keys("r", "s", "r", "r")
    e.wait("3 replaced")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("r"), b"ab Cat conab\nab\n")
    e.quit()


def test_menus():
    path("n", "x\n")
    e = Ed("n")
    e.keys("Escape")
    e.wait("Press a letter")
    e.keys("f")
    s = e.wait("Save As...")
    assert "Exit" in s and "Ctrl+Q" in s
    e.keys("Right")
    e.wait("Undo")
    e.keys("Escape", "M-v")
    e.wait("Line Numbers")
    e.keys("l")
    assert "│  1 x" in e.screen()
    assert "numbers = on" in read("cfg/dcedit/config").decode()
    e.keys("M-v", "l", "F10", "Down", "x")
    s = e.wait("EXIT=")
    assert "EXIT=0" in s, s


def test_unsaved_prompt():
    path("q", "x\n")
    e = Ed("q")
    e.text("y").keys("C-q")
    e.wait("Save the changes")
    e.keys("Escape")
    assert "F1=Help" in e.screen()
    e.keys("C-q", "s")
    e.wait("EXIT=0")
    eq(read("q"), b"yx\n")
    e = Ed("q")
    e.text("z")
    e.quit("d")
    eq(read("q"), b"yx\n")


def test_open_dialog():
    os.makedirs(os.path.join(TMP, "dir/sub"), exist_ok=True)
    path("dir/sub/target.txt", "found it\n")
    path("dir/other.txt", "other\n")
    e = Ed("dir")
    s = e.wait("Open")
    assert "sub/" in s and "other.txt" in s
    e.text("sub").keys("Enter")
    e.wait("target.txt")
    e.text("targ").keys("Enter")
    e.wait("found it")
    e.keys("C-o")
    e.wait("Directory:")
    e.text("../other.txt").keys("Enter")
    s = e.wait("2/2")
    assert "other" in s
    e.keys("M-1")
    e.wait("found it")
    e.keys("F6", "C-w")
    e.wait("found it")
    e.keys("C-o").text("brandnew").keys("Enter")
    e.wait("does not exist")
    e.keys("Enter")
    e.wait("New file")
    e.quit()


def test_mouse():
    path("mo", "hello world\nline two\nthree\n")
    e = Ed("mo")
    e.mouse(4, 3)
    assert e.cursor() == (4, 3)
    e.mouse(8, 2).mouse(8, 2).keys("C-x", "C-s")
    e.wait("Saved")
    eq(read("mo"), b"hello \nline two\nthree\n")
    e.mouse(1, 3, up=False).mouse(6, 3, 32).keys("Delete", "C-s")
    time.sleep(0.2)
    e.wait("Saved")
    eq(read("mo"), b"hello \ntwo\nthree\n")
    e.mouse(3, 0)
    e.wait("Save As...")
    e.mouse(5, 8)
    s = e.wait("EXIT=")
    assert "EXIT=0" in s


def test_scroll_matches_redraw():
    """After scrolling, the terminal must show what a full redraw shows."""
    path("sc", "".join("line %d %s\n" % (i, "x" * (i % 50)) for i in range(500)))
    e = Ed("sc")
    for k in ["Down"] * 25 + ["NPage", "NPage", "Up", "PPage"] + ["Up"] * 22 + ["C-End", "PPage", "C-Home"]:
        e.keys(k)
    for b in (65, 65, 65, 64):
        e.mouse(5, 5, b, up=False)
    a = e.screen()
    for w in (79, 80):
        tmux("resize-window", "-x", str(w), "-y", "24")
        end = time.time() + 5
        while len(e.screen().split("\n")[1]) != w:
            assert time.time() < end, "the new window size was not noticed"
    b = e.screen()
    assert "line 6 " in b and "line 5 " not in b, b
    eq(a, b)
    e.quit()


def test_wide_and_combining():
    path("w", "日本語 e\u0301x\ttab\n")
    e = Ed("w")
    s = e.screen()
    assert "日本語 e\u0301x" in s, s
    e.keys("Right", "Right", "Right", "Right", "Right")
    assert e.cursor() == (9, 2)
    e.keys("BSpace", "BSpace", "BSpace", "C-s")
    e.wait("Saved")
    eq(read("w"), "日本x\ttab\n".encode())
    e.quit()


def test_permissions_and_links():
    p = path("x.sh", "#!/bin/sh\n")
    os.chmod(p, 0o750)
    os.symlink("x.sh", path("link"))
    e = Ed("link")
    e.keys("End").text("a").keys("C-s")
    e.wait("Saved")
    eq(read("x.sh"), b"#!/bin/sha\n")
    assert os.stat(p).st_mode & 0o777 == 0o750 and os.path.islink(path("link"))
    e.quit()
    os.link(p, path("hard"))
    e = Ed("hard")
    e.text("b").keys("C-s")
    e.wait("Saved")
    eq(read("x.sh"), b"b#!/bin/sha\n")
    e.quit()
    assert not [f for f in os.listdir(TMP) if f.startswith(".x.sh") or f.startswith(".hard")]


def test_readonly():
    if os.getuid() == 0:
        return
    p = path("ro", "x\n")
    os.chmod(p, 0o444)
    e = Ed("ro")
    assert "[read only]" in e.screen()
    e.text("y").keys("C-s")
    e.wait("Permission denied")
    e.keys("Enter")
    e.quit("d")
    eq(read("ro"), b"x\n")


def test_changed_on_disk():
    p = path("cd", "x\n")
    e = Ed("cd")
    path("cd", "changed\n")
    e.text("y").keys("C-s")
    e.wait("changed by another program")
    e.keys("Escape")
    eq(read("cd"), b"changed\n")
    e.keys("C-s", "o")
    e.wait("Saved")
    eq(read("cd"), b"yx\n")
    e.quit()


def test_hangup_keeps_work():
    path("hu", "x\n")
    e = Ed("hu")
    e.text("precious ")
    e.screen()
    tmux("kill-server")
    end = time.time() + 5
    while time.time() < end and not os.path.exists(path("hu.save")):
        time.sleep(0.05)
    time.sleep(0.2)
    eq(read("hu.save"), b"precious x\n")
    eq(read("hu"), b"x\n")
    e = Ed("hu")
    e.wait("Unsaved work from an interrupted session is in hu.save", "hu.save")
    e.quit()


def test_stdin_and_line():
    path("ln", "".join("%d\n" % i for i in range(1, 101)))
    e = Ed("+42", "ln")
    assert "Line:42" in e.screen()
    e.quit()
    e = Ed("-", pre="printf 'a\\nb\\n' |")
    assert "│a" in e.screen()
    e.quit("d")


def test_small_windows():
    path("sm", "".join("line %d\n" % i for i in range(100)))
    for w, h in ((1, 1), (2, 2), (10, 3), (20, 6), (30, 8), (200, 60)):
        e = Ed("sm")
        tmux("resize-window", "-x", str(w), "-y", str(h))
        for k in ("Down", "C-f", "Escape", "C-o", "Escape", "M-f", "Escape", "F1", "Escape", "C-End", "M-v", "Escape"):
            e.keys(k)
        tmux("resize-window", "-x", "80", "-y", "24")
        e.wait("F1=Help")
        e.quit()


def test_colors():
    path("c.c", "/* a\n b */ int x = 1; // y\n")
    for mode, want in (("true", "48;2;0;0;170"), ("256", "48;5;19"), ("16", "44")):
        e = Ed("--color", mode, "c.c")
        tmux("set", "-g", "default-terminal", "tmux-256color")
        e.screen()
        s = tmux("capture-pane", "-p", "-e").stdout.decode()
        # tmux without true colour support may convert; it keeps them in the grid
        assert want in s, (mode, s[:600])
        e.quit()
    e = Ed("--ascii", "--color", "none", "c.c")
    s = e.screen()
    assert s.isascii(), s
    e.quit()


def test_random_keys():
    """Random editing must undo back to the original file."""
    seed = int(os.environ.get("SEED", "7"))
    for r in range(int(os.environ.get("ROUNDS", "3"))):
        rnd = random.Random(seed + r)
        data = "".join(rnd.choice(["foo bar", "\tint x;", "ääkkönen ö", "", "    if (a) {", "日本", '"str" # c',
                                   "long line " * 30, "x" * 100])
                       + "\n" for _ in range(60))
        path("rnd.py", data)
        e = Ed("rnd.py")
        moves = [b"\x1b[A", b"\x1b[B", b"\x1b[C", b"\x1b[D", b"\x1b[H", b"\x1b[F", b"\x1b[5~", b"\x1b[6~"]
        moves += [m[:2] + b"1;2" + m[2:] for m in moves[:6]] + [b"\x1b[1;5C", b"\x1b[1;6D", b"\x1b[1;5H", b"\x1b[1;6F"]
        edits = [b"a", b" ", "ä".encode(), b"\r", b"\x7f", b"\x1b[3~", b"\x0b", b"\x04", b"\t", b"\x1b[Z", b"\x18",
                 b"\x03", b"\x16", b"\x1b[2~", b"\x1b\x7f", b"\x1b[3;5~", b"\x1a", b"\x19", b"\x1b[200~x\ny\x1b[201~",
                 b"\x1b[<0;9;9M", b"\x1b[<32;20;12M", b"\x1b[<0;20;12m", b"\x1b[<64;5;5M", b"\x1b[<65;5;5M"]
        for _ in range(40):
            e.raw(b"".join(rnd.choice(moves if rnd.random() < .5 else edits) for _ in range(40)))
        e.wait("F1=Help", "Line:")
        for _ in range(12):
            e.raw(b"\x1a" * 200)
        s = e.wait("Nothing to undo")
        e.keys("C-s")
        s = e.wait("Saved")
        eq(read("rnd.py"), data.encode())
        e.quit()


def main():
    global count
    only = sys.argv[2:]
    failed = 0
    for name, f in list(globals().items()):
        if not name.startswith("test_") or (only and name[5:] not in only):
            continue
        shutil.rmtree(os.path.join(TMP, "cfg"), ignore_errors=True)
        count += 1
        try:
            f()
            print("ok   ", name[5:], flush=True)
        except AssertionError as x:
            failed += 1
            print("FAIL ", name[5:], str(x), flush=True)
    tmux("kill-server")
    shutil.rmtree(TMP, ignore_errors=True)
    print("%d tests, %d failed" % (count, failed))
    sys.exit(failed > 0)


main()
