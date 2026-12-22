#!/usr/bin/env python3
"""Tests for dcedit: runs it in tmux, sends keys and checks the screen and the
files.  Usage: test_dcedit.py ./dcedit-debug"""
import glob, os, pty, random, re, shutil, signal, subprocess, sys, tempfile, time, traceback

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
        for _ in range(20):
            r = tmux("new-session", "-d", "-x", str(w), "-y", str(h), "-c", TMP, cmd)
            if b"server exited" not in r.stderr:
                break
            time.sleep(0.1)  # the old server was still closing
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
    assert s[0].startswith("  File  Edit  Search  View  Tools  Options  Help"), s[0]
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
    assert "~Xa" in s, s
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
    assert "+X" in s and "one 39" in s and s.count("s1 *") == 2, s
    e.keys("F7")
    assert "Line:42" in e.screen()
    e.keys("F6")
    s = e.screen()
    assert "│two" in s and "│one 0" in s
    e.mouse(5, 5, 65, up=False)
    s = e.screen()
    assert "+X" not in s and "one 2" in s and "│two" in s, s  # the wheel moves the other window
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


UP, DOWN, COMMENT = b"\x1b[1;3A", b"\x1b[1;3B", b"\x1f"


def test_move_lines():
    path("mv", "a\nb\nc\nd\n")
    e = Ed("mv")
    e.raw(DOWN).raw(DOWN).text("X").keys("C-s")
    e.wait("Saved")
    eq(read("mv"), b"b\nc\nXa\nd\n")
    e.raw(DOWN * 3).keys("C-s")  # stays before the end of the file
    e.wait("Saved")
    eq(read("mv"), b"b\nc\nd\nXa\n")
    e.keys("Up", "S-Up", "S-Up").raw(UP)  # b and c do not move above the start
    e.keys("C-End").raw(UP).raw(DOWN).keys("C-s")
    e.wait("Saved")
    eq(read("mv"), b"b\nc\nd\nXa\n")
    e.keys("Up", "Up", "S-Up").raw(b"\x1b\x1b[A").text("Z")  # as PuTTY sends it; the selection (c) moves along
    e.keys("C-s")
    e.wait("Saved")
    eq(read("mv"), b"Zb\nd\nXa\n")
    e.quit()
    path("mv", "one\ntwo\nlast")
    e = Ed("mv")
    e.raw(DOWN * 2).keys("C-s")
    e.wait("Saved")
    eq(read("mv"), b"two\nlast\none")
    e.raw(UP).keys("C-s")
    e.wait("Saved")
    eq(read("mv"), b"two\none\nlast")
    e.keys("C-z", "C-z", "C-z", "C-s")
    e.wait("Saved")
    eq(read("mv"), b"one\ntwo\nlast")
    e.quit()


def test_comments():
    def toggled(name, data, want, *keys):
        path(name, data)
        e = Ed(name)
        e.keys(*keys).raw(COMMENT).keys("C-s")
        e.wait("Saved")
        eq(read(name), want.encode())
        e.raw(COMMENT).keys("C-s")
        e.wait("Saved")
        eq(read(name), data.encode())
        e.quit()

    toggled("c1.c", "int a;\nint b;\n", "// int a;\nint b;\n")
    toggled("c2.c", "{\n    a;\n\n\t// b\n        c;\n}\n", "// {\n//     a;\n\n// \t// b\n//         c;\n// }\n", "C-a")
    toggled("c3.py", "if a:\n    b\n      c\nd\n", "if a:\n    # b\n    #   c\nd\n", "Down", "S-Down", "S-Down")
    toggled("c4.css", "a { }\n  b  \n", "/* a { } */\n/*   b   */\n", "C-a")
    toggled("c5.html", "<p>ä</p>\n", "<!-- <p>ä</p> -->\n")
    toggled("c6", "plain\n", "# plain\n")
    toggled("c7.sql", "select 1;\n", "-- select 1;\n")
    for name, data, want in (("d1.conf", ";x\n  #y\n", "x\n  y\n"), ("d2.css", "/**/\n/*a*/\n", "\na\n")):
        path(name, data)
        e = Ed(name)
        e.keys("C-a").raw(COMMENT).keys("C-s")
        e.wait("Saved")
        eq(read(name), want.encode())
        e.quit()
    path("d3.css", "a\nb /* x */ c\n")
    e = Ed("d3.css")
    e.keys("C-a").raw(COMMENT)
    s = e.wait("Line 2 already has a comment")
    assert "d3.css *" not in s
    e.quit()
    path("d4.diff", "+a\n")
    e = Ed("d4.diff")
    e.raw(COMMENT)
    e.wait("has no comments")
    e.quit()
    path("d5.c", "    x\n")  # the cursor stays at its letter, and undo is one step
    e = Ed("d5.c")
    e.keys("Home").raw(COMMENT).text("y")
    assert "~    // yx" in e.screen()
    e.keys("C-z", "C-z")
    assert "│    x" in e.screen() and "d5.c *" not in e.screen()
    e.quit()


def test_change_marks():
    path("cm", "".join("line %d\n" % i for i in range(1, 11)))
    e = Ed("cm")
    e.text("x").keys("Down", "Down", "End", "Enter").text("new").keys("Down", "Down", "C-k")
    s = e.screen().split("\n")
    assert [l[:8] for l in s[2:9]] == ["~xline 1", "│line 2 ", "│line 3 ", "+new    ", "│line 4 ", "-line 6 ", "│line 7 "], s
    e.keys("C-Home", "M-n")
    assert "Line:4" in e.wait("Change 2 of 3")
    e.keys("M-n", "M-n")
    assert "Line:1 " in e.wait("Change 1 of 3")
    e.keys("M-p")
    assert "Line:6" in e.wait("Change 3 of 3")
    e.keys("M-p")
    assert "Line:4" in e.wait("Change 2 of 3")
    e.keys("M-v", "c")
    assert "│xline 1" in e.screen()
    assert "marks = off" in open(os.path.join(TMP, "cfg/dcedit/config")).read()
    e.keys("M-v", "c", "C-z", "C-z", "C-z", "C-z", "C-z")
    s = e.screen()
    assert "│line 1 " in s and "│line 10" in s and "│line 5" in s and "cm *" not in s, s
    e.keys("M-n")
    e.wait("Nothing has changed")
    e.keys("C-End", "Up", "C-k")  # the last line
    assert "-  " in e.screen()
    e.keys("C-s")
    e.wait("Saved")
    assert "\n-" not in e.screen()
    e.quit()
    e = Ed()
    e.text("abc")
    assert "│abc" in e.screen()
    e.keys("M-n")
    e.wait("has not been saved")
    e.keys("M-c")
    e.wait("has not been saved")
    e.quit("d")


def test_show_changes():
    path("sc", "".join("line %d\n" % i for i in range(1, 41)))
    e = Ed("sc")
    e.keys("M-c")
    e.wait("The text is the same")
    e.text("x").keys("C-g").text("20").keys("Enter", "C-k", "C-k", "C-End").text("end").keys("M-c")
    s = e.wait("Changes in sc: +2 -4")
    assert "Line 39 changed" in s and "2 lines deleted at line 20" in s, s
    e.keys("Home")
    s = e.screen()
    assert re.search(r"│ Line 1 changed +│", s.replace("↑", "│")), s
    assert "- line 1 " in s and "+ xline 1" in s and "- line 20" in s and "19   line 19" in s and "20   line 22" in s, s
    e.keys("Tab", "r")
    s = e.wait("Changes in sc: +2 -2")
    e.keys("Enter")
    s = e.screen()
    assert "Enter=" not in s and "~end" in s and "Line:41" in s, s  # the next one
    e.keys("M-c", "Home", "r", "r")
    s = e.wait("The text is the same as on the disk")
    assert "sc *" not in s
    e.keys("C-z", "C-z", "C-z", "C-s")  # every change that was taken back can be undone
    e.wait("Saved")
    eq(read("sc"), ("xline 1\n" + "".join("line %d\n" % i for i in range(2, 41) if i not in (20, 21)) + "end").encode())
    e.text("q")
    path("sc", "other\n")  # compares with what is on the disk now
    e.keys("M-c")
    s = e.wait("Changes in sc")
    assert "- other" in s
    e.keys("Escape").quit("d")


def test_macro():
    path("ma", "one\ntwo\nthree\nfour\nfive\n")
    e = Ed("ma")
    e.keys("F5")
    e.wait("There is no macro yet")
    e.keys("F9")
    assert " REC " in e.wait("Recording")
    e.raw(b"- ").keys("End").raw(b";").keys("Down", "Home", "F9")
    e.wait("Recorded 6 keys")
    e.keys("F5")
    s = e.screen()
    assert "- one;" in s and "- two;" in s and "│three" in s, s
    e.keys("C-z")  # one step
    s = e.screen()
    assert "- one;" in s and "│two" in s, s
    e.keys("C-y", "Down", "Home", "M-t", "m").text("2").keys("Enter")
    e.wait("Played 2 times")
    e.keys("M-t", "m", "Tab", "Tab", "Enter")
    s = e.wait("Played 1 time.")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("ma"), b"- one;\n- two;\n- three;\n- four;\n- five;\n")
    e.quit()
    # searches: each match once, also when the macro is ended from the menu
    path("ma", "a foo b foo\nfoo\n  foo")
    e = Ed("ma")
    e.keys("C-Home", "F9", "C-f").text("foo").keys("Enter").text("xfoo").keys("M-t", "r")
    e.wait("Recorded")
    e.keys("M-t", "m", "M-e")
    e.wait("Played")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("ma"), b"a xfoo b xfoo\nxfoo\n  xfoo")
    e.keys("C-z", "C-s")
    e.wait("Saved")
    eq(read("ma"), b"a xfoo b foo\nfoo\n  foo")
    e.quit()
    # no movement: once; paste and automatic indentation are kept
    path("ma", "  x\n")
    e = Ed("ma")
    e.keys("C-Home", "End", "F9", "Enter").paste("p\nq").keys("F9", "M-t", "m", "M-e")
    e.wait("Played once")
    e.keys("C-s")
    e.wait("Saved")
    eq(read("ma"), b"  x\n  p\nq\np\nq\n")
    e.keys("M-t", "m", "C-a").text("99999999").keys("Enter")
    time.sleep(1)
    e.keys("Escape")
    e.wait("Stopped")
    e.keys("C-z")
    s = e.wait("│q")  # after a slow comparison the marks come in a pause
    assert "Line:5" in s and "~" not in s and "ma *" not in s, s
    e.quit()


def test_monitor_themes():
    path("t.c", "/* a */ int x = 1; // y\n")
    for theme, down, rgb in (("green", 8, "48;2;0;13;1"), ("amber", 2, "48;2;15;9;0")):
        e = Ed("--color", "true", "t.c")
        e.keys("M-o", "t", *["Down"] * down, "Enter")
        e.wait("Theme %s, saved" % theme)
        assert rgb in e.colors()
        assert "theme = " + theme in open(os.path.join(TMP, "cfg/dcedit/config")).read()
        e.quit()


def saved(e, name, want):
    e.keys("C-s")
    e.wait("Saved")
    eq(read(name), want.encode())


ALT_SHIFT = {k: b"\x1b[1;4" + c for k, c in (("up", b"A"), ("down", b"B"), ("right", b"C"), ("left", b"D"), ("end", b"F"))}


def test_invisibles():
    path("iv", "\ta b\nx \t \nn\u00a0b\n   \n")
    e = Ed("iv")
    e.keys("M-i")
    s = e.screen()
    assert "│→       a b  " in s and "│x·→     ·  " in s and "│n␣b" in s and "│···  " in s, s
    assert "invisibles = on" in read("cfg/dcedit/config").decode()
    e.keys("M-e", "e")
    e.wait("end of 2 lines")
    saved(e, "iv", "\ta b\nx\nn\u00a0b\n\n")
    e.keys("M-e", "e")
    e.wait("No line ends")
    e.keys("C-z", "C-Home", "Down", "M-e", "e")
    saved(e, "iv", "\ta b\nx\nn\u00a0b\n\n")
    e.keys("C-z", "C-z", "C-Home", "S-Down", "S-Down", "M-e", "e")  # only the selected lines
    saved(e, "iv", "\ta b\nx\nn\u00a0b\n   \n")
    e.quit()


def test_bookmarks():
    path("bm", "".join("line %d\n" % i for i in range(1, 31)))
    e = Ed("bm")
    e.keys("M-j")
    e.wait("There are no bookmarks")
    e.keys("Down", "M-m", "Down", "Down", "Down", "M-m", "C-End", "Up", "M-m")
    s = e.screen()
    assert "■line 30" in s
    e.keys("M-j")
    assert "Line:2 " in e.wait("Bookmark 1 of 3")
    e.keys("M-k")
    assert "Line:30 " in e.wait("Bookmark 3 of 3")
    e.keys("M-k")
    assert "Line:5 " in e.wait("Bookmark 2 of 3")
    e.keys("C-Home", "Enter", "Enter", "M-j")  # they move with their lines
    s = e.wait("Bookmark 1 of 3")
    assert "Line:4 " in s and "■line 2 " in s and "■line 5 " in s, s
    e.raw(UP).raw(DOWN).raw(DOWN)
    s = e.screen()
    assert "■line 2 " in s and "~line 3" not in s and s.count("■") == 2, s
    e.keys("C-Home", "Down", "Down", "Down").raw(DOWN).raw(DOWN)  # line 3 is moved over line 2
    assert e.screen().count("■line") == 2
    e.keys("M-j", "C-k")  # the line and its mark go away
    s = e.screen()
    assert s.count("■") == 1, s
    e.keys("Escape", "Escape", "M-s", "m")
    e.wait("2 bookmarks removed")
    assert "■" not in e.screen()
    e.quit("d")
    # they are remembered
    e = Ed("bm")
    e.keys("C-Home", "Down", "M-m", "C-End", "M-m")
    e.quit()
    assert ",1,30 " in open(os.path.join(TMP, ".local/state/dcedit/recent")).read()
    e = Ed("bm")
    e.keys("C-Home")
    assert "■line 2" in e.screen()
    e.keys("M-j", "M-j")
    assert "Line:31" in e.wait("Bookmark 2 of 2")
    # a file that is read again keeps them
    path("bm", "".join("LINE %d\n" % i for i in range(1, 6)))
    e.wait("read again", t=6)
    e.keys("C-Home")
    s = e.screen()
    assert "■LINE 2" in s and "■  " in s and s.count("■") == 2, s  # and the end of the file
    e.quit()


def test_palette():
    path("pal1.txt", "one\n" * 20)
    path("pal2.txt", "two\n")
    e = Ed("pal1.txt", "pal2.txt")
    e.keys("C-p")
    s = e.wait("Find a Command")
    assert "New  (File)" in s and "Ctrl+N" in s, s
    e.text("dup li").keys("Enter")
    assert "│one" in e.screen() and "+one" in e.screen()
    e.keys("C-z", "C-p").text("PAL2").keys("Enter")
    assert "│two" in e.screen()
    e.keys("M-1", "C-p").text("17").keys("Enter")
    assert "Line:17 " in e.screen()
    e.keys("C-p").text("trim")
    assert "Remove spaces" in e.screen()
    e.keys("Escape", "C-p").text("cut").keys("Enter")
    e.wait("cannot be used now")
    e.keys("C-p").text("xyzzy")
    e.wait("nothing has this name")
    e.keys("Enter", "Escape", "C-p").text("numbers")
    e.click_text("Line Numbers")
    assert "│  1 one" in e.keys("C-Home").screen()
    e.keys("C-p").text("theme").keys("Enter", "Down", "Enter")
    e.wait("Theme midnight, saved")
    assert "theme = midnight" in read("cfg/dcedit/config").decode()
    e.quit()


def test_shared_theme():
    path("t.c", "/* a */ int x = 1; // y\n")
    nord, midnight, default = "48;2;46;52;64", "48;2;11;16;32", "48;2;28;28;28"
    own, everyone = os.path.join(TMP, "cfg/dcedit/config"), os.path.join(TMP, "cfg/dc/config")
    for d in "dcedit", "dc":
        os.makedirs(os.path.join(TMP, "cfg", d), exist_ok=True)
    path("cfg/dcedit/config", "theme = dark\nnumbers = on\n")  # as older versions wrote unasked
    e = Ed("--color", "true", "t.c")
    assert default in e.colors()
    e.quit()
    path("cfg/dc/config", "# mine\ntheme = nord\ncolor = true\n")
    e = Ed("t.c")
    assert nord in e.colors()
    e.keys("M-o", "t", "Up")
    e.wait("bring the old one back")
    assert midnight in e.colors()
    e.keys("Escape")
    assert nord in e.colors() and midnight not in e.colors()
    e.keys("M-v", "l").screen()  # another setting does not bring the theme along
    assert "theme" not in open(own).read()
    e.keys("M-o", "t", "Up", "Enter")
    e.wait("saved for all")
    assert open(everyone).read() == "# mine\ntheme = midnight\ncolor = true\n"
    assert "theme" not in open(own).read()
    e.quit()
    path("cfg/dcedit/config", "theme = blue\n")
    e = Ed("t.c")
    assert "48;2;0;0;170" in e.colors()
    e.keys("M-v", "l", "M-o", "t", "Up", "Enter")
    e.wait("Theme teletext, saved")
    assert "theme = teletext" in open(own).read() and "midnight" in open(everyone).read()
    e.quit()
    e = Ed("--theme", "light", "t.c")
    assert "48;2;240;246;252" in e.colors()
    e.quit()
    path("cfg/dc/config", "theme = nord\nbackground = terminal\n")
    os.remove(own)
    e = Ed("--color", "true", "t.c")
    assert nord not in e.colors() and "38;2;" in e.colors()
    e.quit()
    e = Ed("--theme", "terminal", "t.c")
    assert "8;2;" not in e.colors() and "8;5;" not in e.colors()
    e.quit()


def test_session():
    path("se1", "".join("one %d\n" % i for i in range(100)))
    path("se2", "".join("two %d\n" % i for i in range(100)))
    path("se3", "three\n")
    e = Ed("-l")
    e.wait("no earlier session")
    e.quit()
    e = Ed("se1", "se2", "se3")
    e.keys("C-g").text("50").keys("Enter", "F4", "F7", "M-2", "C-g").text("70").keys("Enter")
    s = e.screen()
    assert "two 69" in s and "one 49" in s, s
    e.quit()
    os.unlink(path("se3"))
    e = Ed("--last")
    s = e.wait("2 files opened again; 1 no longer exists")
    assert "two 69" in s and "one 49" in s and "├" in s and "Line:70" in s, s
    e.keys("F7")
    assert "Line:50" in e.screen()
    e.keys("F4").kill(signal.SIGHUP)  # a lost connection
    e.wait("EXIT=")
    e = Ed()
    assert "Untitled" in e.screen()
    e.keys("M-f", "i")
    s = e.wait("2 files opened again")
    assert "├" not in s and "one 49" in s, s
    e.keys("M-o", "r").screen()
    assert "session = on" in read("cfg/dcedit/config").decode()
    e.quit()
    e = Ed()
    assert "Line:50" in e.wait("2 files opened again")
    e.quit()
    path("se4", "four\n")
    e = Ed("se4")
    s = e.screen()
    assert "│four" in s and "1/" not in s
    e.keys("M-f", "i")
    e.wait("1/3", "3/3", "2/3")
    e.quit()
    e = Ed("-l", "se1")
    s = e.screen()
    assert " se1 " in s and "1/3" in s, s
    e.quit()


def test_filter():
    path("fl.log", "".join("%s %d\n" % ("Error" if i % 10 == 0 else "ok", i) for i in range(1, 101)) + "x" * 200 + "error\n")
    e = Ed("fl.log")
    e.keys("C-g").text("42").keys("Enter", "M-l").text("error")
    s = e.wait("fl.log: 11 of 101 lines")
    assert "     50 Error 50" in s and "ok" not in s and "    101 " in s and "xxerror" in s, s
    e.keys("Enter")  # the nearest one after the cursor
    s = e.screen()
    assert "Line:50 " in s and "Enter=" not in s, s
    e.keys("F3")
    assert "Line:60 " in e.screen()
    e.keys("M-l", "M-m")
    e.wait("0 of 101", "1 of 101")
    e.keys("M-m", "M-r", "C-a").text("^(error|ok) 9.$")
    e.wait("10 of 101")
    e.keys("C-a").text("(")
    s = e.screen()
    assert ": 0 of 101" in s, s
    e.keys("M-r", "C-a").text("error").keys("M-l")  # the lines without it
    s = e.wait("90 of 101")
    assert "Error" not in s, s
    e.keys("Down", "Down", "Enter")
    e.wait("Line:")
    e.keys("M-l", "M-l", "C-a").text("error 1").keys("C-n")
    s = e.wait("in a new file")
    assert "Error 10" in s and "Error 100" in s and "Error 20" not in s, s
    e.keys("C-w", "d")
    # clicks
    e.keys("M-l", "C-a").text("ok 9")
    e.wait("10 of 101")
    e.click_text("[ ] Whole")
    e.wait("1 of 101")
    e.click_text("[x] Whole")
    e.wait("10 of 101")
    e.mouse(20, 6).mouse(20, 6)
    assert "Line:92 " in e.screen()
    e.quit()


def test_filter_follows():
    path("fo.log", "".join("%s %d\n" % ("warn" if i % 3 == 0 else "info", i) for i in range(300)))
    e = Ed("-f", "fo.log")
    e.keys("M-l").text("warn")
    s = e.wait("100 of 300")
    assert "warn 297" in s and "warn 0 " not in s, s
    with open(path("fo.log"), "a") as f:
        f.write("info 300\nwarn new\nwa")
    s = e.wait("101 of 303", "101 of 302")
    assert "warn new" in s
    with open(path("fo.log"), "a") as f:
        f.write("rn joined\n")
    s = e.wait("102 of 303")
    assert "warn joined" in s, s
    path("fo.log", "warn rotated\n")
    s = e.wait("1 of 1 lines")
    assert "warn rotated" in s and "297" not in s
    e.keys("Escape")
    e.quit()


def test_folder():
    shutil.rmtree(path("dir"), ignore_errors=True)
    os.makedirs(path("dir/sub/deep"))
    os.makedirs(path("dir/.git"))
    path("dir/a.c", "int foo;\nfoo bar\n")
    path("dir/b.txt", "no\n" * 10 + "   Foo here\n")
    path("dir/sub/c.c", "x" * 500 + "foo" + "y" * 5000 + "\n")
    path("dir/sub/deep/l1", "yö foo\r\n".encode("latin-1"))
    path("dir/.git/config", "foo\n")
    path("dir/bin", b"foo\0foo\n")
    os.symlink("..", path("dir/sub/loop"))
    os.mkfifo(path("dir/pipe"))
    e = Ed("dir/a.c")
    e.text("foo ")  # unsaved text counts
    e.keys("M-r")
    e.keys("Escape", "Escape", "M-g")
    s = e.wait("Find in Folder")
    assert TMP + "/dir" in s.replace("│", ""), s
    e.text("foo").keys("Enter")
    s = e.wait("foo: 5 lines in 4 of 5 files")
    assert "      1 foo int foo;" in s and "     11 Foo here" in s and "yö foo" in s and "xxfooyy" in s, s
    assert "sub/c.c" in s and "sub/deep/l1" in s and ".git" not in s and "bin" not in s, s
    e.keys("Tab", "Down", "Enter")
    s = e.screen()
    assert "b.txt" in s and "Line:11  Col:7" in s, s
    e.keys("M-r")
    s = e.wait("foo: 5 lines")
    e.keys("Tab", "Enter")  # the name of a file opens its first line
    assert "Line:1  Col:504" in e.screen()
    e.keys("M-g").text("foo").keys("Tab", "Tab").text("*.c, *.h").keys("Tab", "Space", "Enter")
    s = e.wait("foo: 3 lines in 2 of 2 files")
    e.keys("Escape", "M-g").text("nothing at all").keys("Enter")
    e.wait("Nothing was found in")
    e.keys("Escape", "M-g").text("foo").keys("Tab").text("/nowhere").keys("Enter")
    e.wait("Cannot search in")
    e.keys("Enter", "Escape", "M-g").text("(").keys("M-r", "Enter")
    e.wait("is not valid")
    e.keys("Enter", "Escape")
    e.quit("d")


def test_columns():
    path("co", "one two\nx\n\nfour five\n")
    e = Ed("co")
    e.raw(ALT_SHIFT["down"] * 3)
    assert "COLUMN" in e.screen()
    e.raw(b"- ")
    s = e.screen()
    assert "~- one two" in s and "~- x" in s and "~- four" in s, s
    e.keys("BSpace").text("> ")
    saved(e, "co", "-> one two\n-> x\n-> \n-> four five\n")
    e.keys("C-z")  # typing in a block is one step
    s = e.screen()
    assert "~one two" in s and "~x " in s and "~four" in s, s
    # a block: cut and paste, short lines are filled
    e.keys("C-Home", "Right").raw(ALT_SHIFT["right"] * 2 + ALT_SHIFT["down"] * 3).keys("C-x")
    saved(e, "co", "o two\nx\n\nfr five\n")
    e.keys("Escape", "C-Home", "End", "C-v")
    saved(e, "co", "o twone\nx\n\nfr fiouve\n")
    e.keys("C-z", "C-End", "C-v")  # new lines at the end
    saved(e, "co", "o two\nx\n\nfr five\nne\n\n\nou\n")
    e.quit()

    # past the ends of lines; F8-like start, typing at the right edge, Esc
    path("co", "abc\na\n\nabcdef\n")
    e = Ed("co")
    e.keys("C-Home", "M-b")
    e.wait("Move to select a block")
    e.keys("Down", "Down", "Down", "End", "Right", "Right")
    s = e.screen()
    assert "COLUMN" in s and "Col:9" in s, s
    e.keys("Escape", "Escape", "Escape")
    assert "COLUMN" not in e.screen()
    e.keys("C-Home", "End").raw(ALT_SHIFT["down"] * 3).text("|").text("!")
    saved(e, "co", "abc|!\na  |!\n   |!\nabc|!def\n")
    e.keys("Delete", "BSpace")
    saved(e, "co", "abc|\na  |\n   |\nabc|ef\n")
    e.paste("1\n22\n3\n4")  # a line for each
    saved(e, "co", "abc|1\na  |22\n   |3\nabc|4 ef\n")
    e.paste("Z")
    e.keys("Down").text("q")  # an arrow ends it
    e.keys("C-s")
    e.wait("Saved")
    assert read("co").count(b"Z") == 4 and read("co").count(b"q") == 1, read("co")
    e.keys("M-z", "M-b")
    e.wait("word wrap")
    e.keys("M-z")
    e.quit()

    # wide letters, tabs and the mouse
    path("co", "\tx\n日本語\nabcdefghij\n")
    e = Ed("co")
    e.keys("C-End", "Up", "Right", "Right").raw(ALT_SHIFT["up"] * 2).text("12")
    saved(e, "co", "12\tx\n日12本語\nab12cdefghij\n")
    e.keys("C-z")
    e.mouse(3, 2, 8, up=False).mouse(7, 4, 40, up=False).raw(b"\x1b[<8;8;5m")
    assert "COLUMN" in e.screen()
    e.keys("Delete")
    saved(e, "co", "\tx\n日\nabghij\n")
    e.mouse(3, 2, 8)
    assert "COLUMN" not in e.screen()
    e.quit()

    # commands on the lines of a block
    path("co.c", "a;\nb;\nc;\nd;\n")
    e = Ed("co.c")
    e.raw(ALT_SHIFT["down"]).raw(DOWN).text("X")
    saved(e, "co.c", "c;\nXa;\nXb;\nd;\n")
    e.raw(COMMENT)
    assert "COLUMN" not in e.screen()
    saved(e, "co.c", "c;\n// Xa;\n// Xb;\nd;\n")
    e.keys("Enter").text("k").keys("C-z", "C-z", "C-z", "C-z", "C-z")
    saved(e, "co.c", "a;\nb;\nc;\nd;\n")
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
                 b"\x1b[<65;5;5M", b"\x1b[<65;5;18M", b"\x1b[1;3A", b"\x1b[1;3B", b"\x1f", b"\x1bn", b"\x1bp",
                 b"\x1b[20~", b"\x1b[15~", b"\x1bb", b"\x1bi", b"\x1bm", b"\x1bj", b"\x1bk", b"\x1bee",
                 b"\x1b[1;4A", b"\x1b[1;4B", b"\x1b[1;4C", b"\x1b[1;4D", b"\x1b[1;4F", b"\x1b[<8;9;9M", b"\x1b[<40;14;14M"]
        edits += edits[-7:]
        for _ in range(40):
            e.raw(b"".join(rnd.choice(moves if rnd.random() < .5 else edits) for _ in range(40)))
            e.wait("F1=Help", "Line:")
            a = e.colors()
            e.kill(signal.SIGWINCH)  # everything is drawn again
            b = e.colors()
            assert a == b, a + b
        # taking back every change in the list gives the text of the file
        e.raw(b"\x1b[20~")
        if " REC " in e.screen():
            e.raw(b"\x1b[20~")
        e.keys("M-c")
        for _ in range(400):
            s = e.wait("Enter=Go there", "The text is the same")
            if "The text is the same" in s:
                break
            e.raw(b"r")
        assert "The text is the same" in s and "rnd.py *" not in s and "[" not in s[:80], s
        e.wait("Line:")
        for _ in range(20):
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
            line = [t.lineno for t in traceback.extract_tb(x.__traceback__) if t.name.startswith("test_")][-1]
            print("FAIL ", name[5:], "line %d:" % line, str(x), flush=True)
    tmux("kill-server")
    shutil.rmtree(TMP, ignore_errors=True)
    print("%d tests, %d failed" % (count, failed))
    sys.exit(failed > 0)


main()
