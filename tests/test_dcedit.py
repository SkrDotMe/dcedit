#!/usr/bin/env python3
"""Tests for dcedit: runs it in tmux, sends keys and checks the screen and the
files.  Usage: test_dcedit.py ./dcedit-debug"""
import glob, os, pty, random, re, shutil, signal, subprocess, sys, tempfile, time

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
        cmd = "%s env -u XDG_STATE_HOME XDG_CONFIG_HOME=%s/cfg HOME=%s LANG=C.UTF-8 %s %s %s 2>%s; echo EXIT=$?; sleep 60" % (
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

    def click_text(self, text):
        for y, l in enumerate(self.screen().split("\n")):
            if text in l:
                return self.mouse(l.index(text), y)
        raise AssertionError("no %r on the screen" % text)

    def kill(self, sig=signal.SIGKILL):
        """kill -9, as if the machine had crashed"""
        for p in glob.glob("/proc/[0-9]*/environ"):
            try:
                if ("HOME=" + TMP + "\0").encode() in open(p, "rb").read() and \
                        open(p.replace("environ", "comm")).read().startswith("dcedit"):
                    os.kill(int(p.split("/")[2]), sig)
            except OSError:
                pass

    def colors(self):
        time.sleep(0.12)
        return tmux("capture-pane", "-p", "-e").stdout.decode()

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


def backups():
    return glob.glob(os.path.join(TMP, ".local/state/dcedit/*.bak"))


def config(text):
    os.makedirs(os.path.join(TMP, "cfg/dcedit"), exist_ok=True)
    path("cfg/dcedit/config", text)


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
    e.click_text("Exit")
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
    e.wait("You do not have the right")
    e.keys("Escape")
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
    while time.time() < end and not backups():
        time.sleep(0.05)
    time.sleep(0.2)
    eq(read("hu"), b"x\n")
    e = Ed("hu", w=81)
    e.wait("An interrupted session left unsaved changes to")
    e.keys("r")
    e.wait("precious x")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("hu"), b"precious x\n")
    assert not backups()
    e.quit()


def test_automatic_backup():
    config("backup = 1\n")
    path("ab", "yö\r\n".encode("latin-1"))
    e = Ed("ab")
    e.text("one ")
    time.sleep(1.6)
    assert len(backups()) == 1
    assert os.stat(backups()[0]).st_mode & 0o777 == 0o600
    e.kill()
    e = Ed("ab")
    e.wait("An interrupted session")
    e.keys("n")  # not now: it is offered again
    e.quit()
    e = Ed("ab")
    e.wait("An interrupted session")
    e.keys("Enter")
    e.wait("one yö")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("ab"), "one yö\r\n".encode("latin-1"))
    assert not backups()
    e.text("two ")
    time.sleep(1.6)
    assert backups()
    e.quit("d")
    assert not backups()
    e = Ed()  # a text without a name
    e.text("nameless")
    time.sleep(1.6)
    e.kill()
    e = Ed()
    e.wait("An interrupted session")
    e.keys("Enter")
    e.wait("nameless")
    e.quit("d")
    assert not backups()


def test_other_session_is_not_recovered():
    config("backup = 1\n")
    path("os", "x\n")
    pid, fd = pty.fork()
    if not pid:
        os.environ.update(HOME=TMP, XDG_CONFIG_HOME=TMP + "/cfg", TERM="xterm")
        os.environ.pop("XDG_STATE_HOME", None)
        os.execv(BIN, ["dcedit", path("os")])
    time.sleep(0.5)
    os.write(fd, b"abc")
    time.sleep(1.6)
    e = Ed("os")
    s = e.screen()
    assert "Another dcedit" in s and "abc" not in s, s
    e.quit()
    assert backups()
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    os.close(fd)


def test_sudo():
    if os.getuid() == 0:
        return
    os.makedirs(os.path.join(TMP, "fakebin"), exist_ok=True)
    p = path("root.conf", "old\n")
    path("fakebin/sudo", """#!/bin/sh
printf 'Password: ' > /dev/tty
read p < /dev/tty
[ "$p" = good ] || { echo 'Sorry, try again.'; exit 1; }
[ "$1" = -- ] && shift
for f; do :; done
chmod 644 "$f"
"$@"
r=$?
chmod 444 "$f"
exit $r
""")
    os.chmod(path("fakebin/sudo"), 0o755)
    os.chmod(p, 0o444)
    e = Ed("root.conf", env="PATH=%s/fakebin:/usr/bin:/bin" % TMP)
    e.text("new ").keys("C-s")
    e.wait("Save with sudo")
    e.keys("u")
    e.wait("Password:")
    e.text("bad").keys("Enter")
    e.wait("Press Enter to go back")
    e.keys("Enter")
    e.wait("Not saved")
    eq(read("root.conf"), b"old\n")
    e.keys("C-s", "Enter")
    e.wait("Password:")
    e.text("good").keys("Enter")
    e.wait("Saved root.conf")
    eq(read("root.conf"), b"new old\n")
    e.text("more ")
    assert "more " in e.screen() and "root.conf *" in e.screen()
    e.quit("d")


def test_default_theme_is_dark():
    path("d", "x\n")
    e = Ed("--color", "256", "d")
    assert "48;5;234" in e.colors()
    e.quit()


def test_word_wrap():
    long = " ".join("word%03d" % i for i in range(60))
    path("wr", "first\n" + long + "\nlast\n")
    e = Ed("wr", w=60)
    assert "last" in e.screen()
    e.keys("M-z")
    s = e.screen()
    assert "word006 \n" in re.sub(r" +[^ \w\n]\n", " \n", s) or "word006" in s.split("\n")[3], s
    assert "word059" in s and "last" in s, s
    for i in range(60):
        assert "word%03d" % i in s, s  # no word is cut
    e.keys("Down", "Down")  # the second row of the long line
    x, y = e.cursor()
    assert (x, y) == (1, 4) and "Line:2 " in e.screen()
    e.keys("End")
    assert e.cursor()[1] == 4
    e.keys("Home")
    assert e.cursor() == (1, 4)
    e.text("NEW ")
    e.keys("C-End", "Up", "Up")
    assert "Line:2 " in e.screen()
    e.mouse(1, 5)
    assert e.cursor() == (1, 5)
    e.keys("C-s")
    e.wait("Saved")
    assert b"NEW " in read("wr") and read("wr").count(b"\n") == 3
    e.quit()
    path("wl", "x" * 5000 + "\n" + "end\n")
    e = Ed("wl", w=60)  # wrapping is remembered
    e.keys("NPage", "NPage", "NPage", "NPage", "Down")
    assert "Line:1 " in e.screen()
    e.keys("C-End")
    s = e.screen()
    assert "end" in s and "xxx" in s
    e.keys("PPage", "PPage", "PPage", "PPage", "PPage", "PPage", "PPage")
    assert e.cursor()[1] == 2 and "Line:1 " in e.screen()
    e.quit()


def test_matches_are_shown():
    path("ma", "foo bar Foo\nbar\nfoo\n")
    e = Ed("--color", "256", "ma")
    e.keys("C-f").text("foo")
    assert "48;5;222" in e.colors()  # already while typing
    e.keys("Enter")
    e.wait("Match 1 of 3")
    e.keys("F3")
    e.wait("Match 2 of 3")
    e.raw(b"\x1b[1;2R")
    e.wait("Match 1 of 3")
    assert "48;5;222" in e.colors()
    e.keys("Escape", "Escape")
    assert "48;5;222" not in e.colors()
    e.quit()


def test_regex():
    path("re", "key=val\nyö 12 äää 345\nkey2=x\n")
    e = Ed("re")
    e.keys("C-r").text(r"^(\w+)=(.*)$").keys("Tab").text(r"\2: \1\n-").keys("M-r", "M-a")
    e.wait("2 replaced")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("re"), "val: key\n-\nyö 12 äää 345\nx: key2\n-\n".encode())
    e.keys("C-Home", "C-f").text(r" .{3} \d+").keys("Enter")
    e.wait("Match 1 of 1")
    assert "Line:3  Col:14" in e.screen()
    e.keys("C-f").text("(").keys("Enter")
    e.wait("not valid")
    e.keys("C-r").text(r"[äö]").keys("Tab").text("<\\0>").keys("Enter")
    e.wait("Replace this one?")
    e.keys("r", "s", "a")
    e.wait("replaced")
    e.keys("C-s")
    e.wait("Saved")
    assert "<ä>" in read("re").decode()
    e.quit()


def test_brackets():
    path("br.c", "int f(int a) {\n  g(\")\", '}'); /* } */\n}\n")
    e = Ed("--color", "256", "br.c")
    e.keys("End")
    assert "48;5;114" in e.colors()
    e.keys("C-b")
    assert "Line:3  Col:1" in e.screen()
    e.keys("C-b")
    assert "Line:1  Col:14" in e.screen()
    e.quit()


def test_reload():
    p = path("rl", "a\nb\nc\n")
    e = Ed("rl")
    e.keys("Down", "Down")
    time.sleep(0.05)
    path("rl", "new\na\nb\nc\n")
    s = e.wait("was changed by another program")
    assert "│new" in s and "Line:4" in s and "rl *" not in s, s  # the cursor stays on its text
    e.keys("C-z")
    assert "│new" not in e.screen() and "rl *" in e.screen()
    e.keys("C-y")
    assert "rl *" not in e.screen()
    e.text("X")
    path("rl", "other\n")
    s = e.wait("File, Reload")
    assert "│Xa" in s, s
    e.keys("M-f", "r")
    s = e.wait("Read again")
    assert "other" in s and "Xa" not in s
    os.unlink(p)
    e.wait("was deleted by another program")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("rl"), b"other\n")
    e.quit()


def test_follow():
    p = path("log", "".join("row %d\n" % i for i in range(50)))
    e = Ed("-f", "log")
    assert "row 49" in e.screen() and "FOLLOW" in e.screen()
    with open(p, "ab") as f:
        f.write("uusi ä".encode()[:-1])
        f.flush()
        time.sleep(0.5)
        f.write("ä".encode()[1:] + b" rivi\nnext\n")
    s = e.wait("next")
    assert "uusi ä rivi" in s and "log *" not in s, s
    e.keys("C-Home")
    with open(p, "ab") as f:
        f.write(b"later\n")
    time.sleep(0.6)
    assert "later" not in e.screen()  # reading elsewhere is not disturbed
    e.keys("C-End")
    e.wait("later")
    os.rename(p, p + ".1")
    path("log", "rotated\n")
    e.wait("rotated")
    assert "row 4" not in e.screen()
    e.text("z")
    assert "FOLLOW" not in e.screen()
    e.quit("d")


def test_recent_files():
    path("r1.txt", "".join("%d\n" % i for i in range(1, 101)))
    path("r2.txt", "two\n")
    e = Ed("+42", "r1.txt")
    e.keys("Right")
    e.quit()
    e = Ed("r2.txt")
    e.keys("M-f")
    s = e.wait("r1.txt")
    assert "1 r1.txt" in s and "1 r2.txt" not in s
    e.keys("1")
    e.wait("Line:42  Col:2")
    e.quit()
    e = Ed("r1.txt")
    assert "Line:42  Col:2" in e.screen()
    e.quit()
    os.unlink(path("r2.txt"))
    e = Ed()
    e.keys("M-f").click_text("r2.txt")
    e.wait("does not exist any more")
    e.quit()


def test_split():
    path("s1", "".join("one %d\n" % i for i in range(40)))
    path("s2", "two\n")
    e = Ed("s1", "s2")
    e.keys("F4")
    s = e.screen()
    assert s.count("one 3\n") + s.count("one 3 ") == 2, s
    e.keys("F7", "C-End")
    s = e.screen()
    assert "one 39" in s and "one 0" in s
    e.mouse(1, 2).text("X").keys("Enter")  # the upper window, same file
    s = e.screen()
    assert "│X" in s and "one 39" in s and s.count("s1 *") == 2, s
    e.keys("F7")
    assert "Line:42" in e.screen()
    e.keys("F6")
    s = e.screen()
    assert "│two" in s and "│one 0" in s
    e.mouse(5, 5, 65, up=False)
    s = e.screen()
    assert "│X" not in s and "one 2" in s and "│two" in s, s  # the wheel moves the other window
    rows = [i for i, l in enumerate(s.split("\n")) if l.startswith("├")][0]
    e.mouse(10, rows, up=False).mouse(10, rows + 4, 32)
    s = e.screen()
    assert [i for i, l in enumerate(s.split("\n")) if l.startswith("├")][0] == rows + 4
    e.keys("C-w")
    s = e.screen()
    assert "two" not in s and s.count(" s1 *") == 2
    e.keys("F4")
    assert "├" not in e.screen()
    e.keys("F4", "C-w", "d")
    s = e.screen()
    assert s.count("Untitled") == 2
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
        for k in ("Down", "C-f", "Escape", "C-o", "Escape", "M-f", "Escape", "F1", "Escape", "C-End", "M-v", "Escape",
                  "F4", "Down", "F7", "M-z", "Up", "M-o", "Escape", "M-z", "F4"):
            e.keys(k)
        tmux("resize-window", "-x", "80", "-y", "24")
        e.wait("F1=Help")
        e.quit()


def test_colors():
    path("c.c", "/* a\n b */ int x = 1; // y\n")
    for mode, want in (("true", "48;2;0;0;170"), ("256", "48;5;19"), ("16", "44")):
        e = Ed("--theme", "blue", "--color", mode, "c.c")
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
                 b"\x1bz", b"\x1bOS", b"\x1b[18~", b"\x02", b"\x1b[<0;9;13M", b"\x1b[<0;9;9M", b"\x1b[<32;20;12M",
                 b"\x1b[<0;20;12m", b"\x1b[<64;5;5M",
                 b"\x1b[<65;5;5M", b"\x1b[<65;5;18M"]
        for _ in range(40):
            e.raw(b"".join(rnd.choice(moves if rnd.random() < .5 else edits) for _ in range(40)))
            e.wait("F1=Help", "Line:")
            a = e.colors()
            e.kill(signal.SIGWINCH)  # everything is drawn again
            b = e.colors()
            assert a == b, a + b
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
        for d in ("cfg", ".local"):
            shutil.rmtree(os.path.join(TMP, d), ignore_errors=True)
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
