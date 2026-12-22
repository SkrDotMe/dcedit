# dcedit

A text editor in the style of MS-DOS Edit for Linux terminals, written in plain
C. It has the menus, dialogs, shadows and two windows of the original, and the
keys people know today, such as Ctrl+S and Ctrl+C. It is made for use over SSH
and needs nothing but libc: no ncurses and no terminfo.

![Searching with a regular expression](screenshots/find.png)

## Screenshots

dcedit in Windows Terminal.

Two windows: source code above, a log that is being followed below.

![Two windows](screenshots/split.png)

Any command by a part of its name.

![Finding a command](screenshots/palette.png)

Only the lines of a log that have a text.

![Filtering lines](screenshots/filter.png)

A regular expression in all files of a folder.

![Results of a folder](screenshots/folder.png)

The File menu with the recent files.

![The File menu](screenshots/menu.png)

What has changed since the last save.

![The list of changes](screenshots/changes.png)

The blue theme, with three lines selected, and the amber monitor.

![The blue theme](screenshots/blue.png)

![The amber theme](screenshots/amber.png)

## Build

You need a C compiler and make.

```sh
make
sudo make install          # optional, installs to /usr/local
```

`make static` builds `dcedit-static`, a single file without any shared
libraries. You can copy it to other Linux machines with the same processor
architecture. `make install` also installs the manual page (`man dcedit`) and
completion of the options for bash and zsh. `make test` runs the tests; it needs python3 and tmux.

### Optional: libraries for testing

**You can skip this.** Building with `make`, installing and using dcedit do not need it.
Only `make test` and `make debug` use AddressSanitizer and
UndefinedBehaviorSanitizer, which look for memory errors. If the linker then says
`cannot find libasan.so`, install them:

| System | Command |
|---|---|
| Fedora, RHEL, Rocky, Alma | `sudo dnf install libasan libubsan` |
| Debian, Ubuntu | `sudo apt install build-essential`, which has them |

## Usage

```sh
dcedit                          # new file
dcedit notes.txt app.conf       # one or more files
dcedit +42 main.c               # put the cursor on line 42
dcedit /etc                     # choose a file from a directory
dcedit -l                       # the files and windows of the last time
dmesg | dcedit -                # edit the output of a command
dcedit -f /var/log/syslog       # follow a log, like tail -f
ssh -t server dcedit file.txt   # run it on another machine
EDITOR=dcedit git commit        # as the editor of other programs
```

Press `Esc` for the menus and `F1` for the keys. You need not remember any other:
`Ctrl+P` finds a command or a file when you type a part of its name. The line at the bottom explains
each menu item.

| Key | |
|---|---|
| `Esc`, `F10`, `Alt`+letter | menus |
| `Ctrl+P` | find a command or a file by its name, or type the number of a line |
| `Ctrl+N` `Ctrl+O` `Ctrl+S` `Ctrl+W` `Ctrl+Q` | new, open, save, close, exit |
| `Ctrl+Z` `Ctrl+Y` | undo, redo |
| `Ctrl+X` `Ctrl+C` `Ctrl+V` `Ctrl+A` | cut, copy, paste, select all |
| `Shift`+arrows, or `F8` and then arrows | select |
| `Ctrl+F` `F3` `Shift+F3` `Ctrl+R` | find, next, previous, replace |
| `Alt+L` | show only the lines that have a text |
| `Alt+G` `Alt+R` | find in the files of a folder, show the results again |
| `Alt+M` `Alt+J` `Alt+K` | set a bookmark, go to the next or previous one |
| `Ctrl+G` `Ctrl+B` | go to a line, or to the matching bracket |
| `Alt+Shift`+arrows, or `Alt+B` and then arrows | select a block between two columns |
| `Ctrl+K` `Ctrl+D` | delete or duplicate the line |
| `Alt+Up` `Alt+Down` | move the line or the selected lines |
| `Ctrl+/` | make the lines comments, or text again |
| `Tab` `Shift+Tab` | indent the selected lines, or undo it |
| `F6`, `Alt+1` to `Alt+9` | switch between open files |
| `F4` `F7` | split the window, go to the other window |
| `Alt+Z` | wrap long lines |
| `Alt+I` | show tabs, and spaces at the ends of lines |
| `Alt+C` `Alt+N` `Alt+P` | show the changes, go to the next or previous one |
| `F9` `F5` | record a macro, play it |

The mouse works in the menus, dialogs, text and scroll bar. Hold `Shift` to
select with the mouse as the terminal does, or start with `--no-mouse`.

| Option | |
|---|---|
| `-f`, `--follow` | show new lines as the files grow |
| `-l`, `--last` | open the files and windows of the last time |
| `-t`, `--theme NAME` | the colors for this time, see [Themes](#themes) |
| `--color MODE` | `auto`, `true`, `256`, `16` or `none` |
| `--ascii`, `--unicode` | draw lines with ASCII or with line characters |
| `--no-mouse` | leave the mouse to the terminal |

## Settings

The choices of the Options and View menus are kept in `~/.config/dcedit/config`.
Two settings are only in that file: `backup = 30` is the number of seconds
between backups of unsaved text, and `history = no` stops dcedit from remembering
recent files, bookmarks and sessions. `0` as the number of seconds turns the timed backups off.

## Themes

| Theme | |
|---|---|
| `default` | the original dark look |
| `midnight` | dark blue with clear colors |
| `nord`, `gruvbox`, `dracula`, `solarized`, `tokyo-night`, `catppuccin`, `rose-pine` | the well-known palettes |
| `ember` | glowing reds and yellows |
| `paper`, `snow` | light: warm and cool |
| `green`, `amber` | old monitors |
| `contrast` | strong colors on black, the easiest to read |
| `colorblind` | nothing depends on telling red from green |
| `mono` | grays only |
| `terminal` | the 16 colors and the background of your terminal |
| `aurora`, `forest`, `candy`, `lagoon`, `neon`, `fjord`, `harvest` | more colorful ones |
| `slate`, `teletext` | calm grays; bright colors on black, like on an old TV |
| `blue` | MS-DOS Edit; only in dcedit, the other programs show `midnight` |

Choose one with "Theme..." in the Options menu, or with `Ctrl+P`: the arrow keys show
each at once, `Enter` keeps it and `Esc` brings the old one back. The old names `dark`
and `light` still work; they are `default` and `snow` now.

### Settings shared by the dc programs

This is optional. If you make the file `~/.config/dc/config`, all dc programs that
know it take their theme from there, and choosing one in any of them changes it for
all:

```ini
theme = nord
background = theme   # or terminal: leave the background alone
color = auto         # or none, 16, 256, true
mouse = yes
ascii = no
```

A theme on the command line or in the configuration file of dcedit goes before
it. Your own themes can be in `~/.config/dc/themes/NAME.theme`, with lines such as
`background = #101418`; the names of the colors are in `dckit.h`.

## Features

- **Search** shows all matches in color while you type, and tells which of them
  you are at. Regular expressions are the extended ones of POSIX, and also `\w`,
  `\d` and `\t`. In the replacement `\1` to `\9` are the groups, `\0` is the whole
  match and `\n` starts a new line.
- **Filter Lines** (`Alt+L`) shows only the lines that have a text, or only those
  that do not. `Enter` goes to the line, and `Ctrl+N` makes a new file of the lines.
  While a log is followed, its new lines appear here too.
- **Find in Folder** (`Alt+G`) searches the files of a folder and of the folders in it,
  and `Enter` opens a result. It uses the unsaved text of open files, and leaves out
  binary files, `.git` and symbolic links.
- **Blocks between two columns.** Hold `Alt+Shift` and move, drag with `Alt` and the
  mouse, or press `Alt+B`. What you type goes to every line of the block. Cut, copy and
  paste handle it as a rectangle. `Esc` ends it.
- **Bookmarks** (`Alt+M`) are a square at the left edge. They move with their lines and
  are still there when you open the file again.
- **The last session** comes back with `dcedit -l` or File, Open Last Session, also
  after a lost connection. Options, Reopen Last Session does it whenever you start
  dcedit without a file name.
- **Two windows** show two files, or two places of the same file. Drag the border
  between them with the mouse to change their size.
- **Files you may not write to** can be saved with sudo. It asks for the password
  itself; dcedit never sees it. Only the saving runs as root.
- **Changes since the last save** are marked at the left edge: `+` a new line, `~` a
  changed line, `-` lines were deleted above this one. `Alt+C` compares the text with
  the file on the disk and can put back the old text of a single change. View, Change
  Marks hides the marks.
- **Macros.** `F9` records your keys until you press it again, and `F5` plays them.
  Tools, Play Many Times repeats them a number of times or to the end of the file.
  `Ctrl+Z` takes back all that a macro did, and `Esc` stops it. Clicks of the mouse are
  not recorded, and the macro is forgotten when you leave the editor.
- **Invisible characters.** `Alt+I` shows tabs, no-break spaces and the spaces at the
  ends of lines. Edit, Trim Line Ends removes the last ones.
- **Comments.** `Ctrl+/` knows the comment marks of the file type, and uses `#` if it
  does not know the type.
- **Unsaved text is backed up** every 30 seconds to `~/.local/state/dcedit`. After
  a crash, a power cut or a lost SSH connection dcedit offers it when you open the
  file again. The backup is removed when you save or close the file.
- **Changes by other programs** are noticed. If you have no unsaved changes, the
  file is read again, and `Ctrl+Z` brings the old text back. Otherwise nothing is
  lost: File, Reload reads the file when you want it.
- **Recent files** are in the File menu, and a file opens where you left it.
- **Following a log** works with View, Follow File as well. It also handles a log
  that is cut short or replaced by logrotate. Move up to read in peace, and to the
  end with `Ctrl+End` to follow again.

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
- **Syntax colors** cover about 20 file types and are deliberately simple.
- **Limits.** The whole file is kept in memory, a line can be at most 256 MB.
  Searching works on one line at a time.

Only the cells that change are sent to the terminal. Typing a letter takes about
200 bytes and scrolling by a line about 300. An idle editor only looks once a
second whether the file has changed, which takes practically no CPU. A file
of 110 MB opens in about 0.2 seconds on a desktop computer.
