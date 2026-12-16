# dcedit

A text editor in the style of MS-DOS Edit for Linux terminals, written in plain
C. It has the menus, dialogs, shadows and the blue screen of the original, and
the keys people know today, such as Ctrl+S and Ctrl+C. It is made for use over
SSH and needs nothing but libc: no ncurses and no terminfo.

![The editor, a menu, the Open dialog and the dark theme](preview.png)

## Build

You need a C compiler and make.

```sh
make
sudo make install          # optional, installs to /usr/local/bin
```

`make static` builds `dcedit-static`, a single file without any shared
libraries. You can copy it to other Linux machines with the same processor
architecture. `make test` runs the tests; it needs python3 and tmux.

## Usage

```sh
dcedit                          # new file
dcedit notes.txt app.conf       # one or more files
dcedit +42 main.c               # put the cursor on line 42
dcedit /etc                     # choose a file from a directory
dmesg | dcedit -                # edit the output of a command
ssh -t server dcedit file.txt   # run it on another machine
EDITOR=dcedit git commit        # as the editor of other programs
```

Press `Esc` for the menus and `F1` for the keys. The line at the bottom explains
each menu item.

| Key | |
|---|---|
| `Esc`, `F10`, `Alt`+letter | menus |
| `Ctrl+N` `Ctrl+O` `Ctrl+S` `Ctrl+W` `Ctrl+Q` | new, open, save, close, exit |
| `Ctrl+Z` `Ctrl+Y` | undo, redo |
| `Ctrl+X` `Ctrl+C` `Ctrl+V` `Ctrl+A` | cut, copy, paste, select all |
| `Shift`+arrows, or `F8` and then arrows | select |
| `Ctrl+F` `F3` `Shift+F3` `Ctrl+R` | find, next, previous, replace |
| `Ctrl+G` | go to a line |
| `Ctrl+K` `Ctrl+D` | delete or duplicate the line |
| `Tab` `Shift+Tab` | indent the selected lines, or undo it |
| `F6`, `Alt+1` to `Alt+9` | switch between open files |

The mouse works in the menus, dialogs, text and scroll bar. Hold `Shift` to
select with the mouse as the terminal does, or start with `--no-mouse`.

| Option | |
|---|---|
| `-t`, `--theme NAME` | `blue`, `dark` or `light` |
| `--color MODE` | `auto`, `true`, `256`, `16` or `none` |
| `--ascii`, `--unicode` | draw lines with ASCII or with line characters |
| `--no-mouse` | leave the mouse to the terminal |

The choices of the Options and View menus are kept in `~/.config/dcedit/config`.

## Good to know

- **Clipboard.** Copied text also goes to the clipboard of your own computer if
  the terminal supports OSC 52. Most do, PuTTY does not. Paste from your computer
  with the paste key of the terminal.
- **Files stay as they are.** CR LF line endings, Latin-1 text, a missing last
  line break and even binary bytes are kept. The type of indentation is taken
  from the file.
- **Saving is safe.** The text is written to a new file that then replaces the old
  one, so a full disk does not destroy the file. Permissions, the owner and
  symbolic links are kept. If that is not possible, for example with hard links,
  the file is written in place. dcedit warns if another program has changed it.
- **Lost connections.** If SSH breaks, unsaved changes are kept in `NAME.save`.
- **Syntax colors** cover about 20 file types and are deliberately simple.
- **Limits.** The whole file is kept in memory, a line can be at most 256 MB, and
  long lines are not wrapped. Searching looks for plain text, one line at a time.

Only the cells that change are sent to the terminal. Typing a letter takes about
200 bytes, scrolling by a line about 300, and an idle editor uses no CPU. A file
of 110 MB opens in about 0.2 seconds on a desktop computer.
