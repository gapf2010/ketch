# Ketch

A small FTP and SFTP client for Linux, written in C. It comes in two versions
that share all their connection code:

- `ketch`, with a GTK 3 window
- `ketch-tui`, for the terminal, using ncurses; it needs no desktop, so it also
  works over SSH

Their only dependencies are GTK 3 (for `ketch`), ncurses (for `ketch-tui`), GLib
and libssh2. FTP is implemented directly on sockets.

![Ketch](docs/screenshot.png)

## Build

Debian/Ubuntu:

    sudo apt install build-essential pkg-config libgtk-3-dev libncurses-dev libssh2-1-dev
    make
    ./ketch          # or ./ketch-tui

Fedora: `sudo dnf install gcc make pkgconf-pkg-config gtk3-devel ncurses-devel libssh2-devel`
Arch: `sudo pacman -S base-devel gtk3 ncurses libssh2`
Slackware 15.0: everything needed is in a full installation.

`make` builds both programs. `make ketch-tui` builds only the terminal version
and doesn't need GTK, and `make ketch` doesn't need ncurses. `make NO_SFTP=1`
builds FTP-only programs with no libssh2 dependency. GNU make is required
(`gmake` on the BSDs).

Packaging files for Debian and Ubuntu, Fedora, Arch Linux and Slackware are
included; see [packaging/README.md](packaging/README.md).

To get Ketch in your applications menu with its icon, install it:

    sudo make install          # system-wide, in /usr/local
    make install PREFIX=~/.local   # or just for you

`make install-gui` and `make install-tui` install just one of the two.
`make uninstall` (with the same `PREFIX`) removes it. On X11 the icon built into
the program always shows. On Wayland the desktop can only find it through the
installed `ketch.desktop` file, so a Ketch that isn't installed has no icon
there. If it's missing right after installing, log out and back in.

## Use

Ketch starts on SFTP and port 22 (FTP and port 21 in a `NO_SFTP` build). Fill in
the top bar and press Connect, or Enter in any of its text fields. Enter only
connects; to disconnect, use the button. Typing `sftp://host` or `ftp://host`
also picks the protocol and its default port.
An empty FTP username logs in as `anonymous`.

## The terminal version

    ketch-tui                      # start without connecting
    ketch-tui sftp://user@host     # connect to an address (sftp:// is the default)
    ketch-tui ftp://user@host:2121
    ketch-tui "My server"          # connect to a saved host by its name

The screen has the same parts as the window: the log at the top, local files on
the left, remote files on the right and the queue at the bottom. Press F1 or `?`
for the full list of keys. The main ones:

| Key | Does |
|---|---|
| Tab, Left, Right | move between the local panel, the remote panel and the queue |
| Enter, Backspace | open a folder, go up one |
| Space or Insert | mark a file or folder (`*` marks everything) |
| F5 or `c` | copy the marked items, or the one under the cursor, to the folder shown in the other panel; existing files are asked about one by one |
| F8, `d` or Delete | delete (asks first); in the queue, remove or stop an item |
| F2 or `o` | connect by typing an address |
| F3 or `h` | saved hosts: connect, add, edit and delete |
| F9 or `x` | disconnect |
| `p`, `R`, `C` | pause or resume the queue, retry failed items, clear finished ones |
| `g` | go to a folder by typing its path |
| F10 or `q` | quit (asks first if transfers are still running) |

Every function key also has a letter, since some terminals don't pass function
keys on. Both versions share saved hosts and trusted host keys,
and log in, prompt for passwords and handle transfers in the same way, so
everything below applies to both. Where the window drags and drops, the terminal
version marks and copies; there's no drag-and-drop from a file manager.

## Saved connections

Connections... opens your list of hosts. New adds one, starting from whatever is
in the top bar, and Edit changes one. Each host keeps its name, protocol, host or
IP address, port, username and, for SFTP, an SSH key.

Double-click a host, or select it and press Connect. Ketch connects straight away
and asks only for what the login needs: the passphrase of an encrypted key, or a
password if no key worked and the server takes passwords. Each is asked for once
per connection, so transfers and reconnects don't ask again. Three wrong tries end
the attempt, and Cancel stops it. Passwords and passphrases are never written to
disk.

The list is stored in `~/.config/ketch/connections.ini`, readable only by you.

Queued items belong to the server they were added for. If you connect to a
different one while items are waiting, the queue pauses until you press Resume
or remove them.

## SSH keys

SFTP logs in with the same keys as your `ssh` command, so if `ssh user@host`
works, leave the password empty and press Connect. A host saved with its own key
uses that key and no other: from `ssh-agent` if it's loaded there, otherwise from
the file. Without a saved key, Ketch tries, in order:

1. Keys loaded in `ssh-agent` (through `SSH_AUTH_SOCK`)
2. `IdentityFile` entries for the host in `~/.ssh/config`, or otherwise
   `~/.ssh/id_ed25519`, `id_ecdsa` and `id_rsa`
3. A password, which you're asked for if the server accepts one

If a key has a passphrase, Ketch asks for it once it knows the server accepts
that key, and keeps it in memory only until you disconnect. It is never stored
on disk. An empty username means the `User` from `~/.ssh/config`, or else your
local username.

From `~/.ssh/config`, Ketch reads only `Host`, `User`, `IdentityFile` and
`IdentitiesOnly`. `Match` blocks and `Include` are ignored, and so are `HostName`
and `Port`, so type the real host and port rather than an alias. With
`IdentitiesOnly yes`, the agent is skipped entirely. Private keys that other
users can read are ignored, as `ssh` does. Hardware-backed (`-sk`) key files
aren't supported.

| Action | How |
|---|---|
| Upload or download | Drag between the local and remote panels |
| Transfer into a subfolder | Drop onto that folder's row |
| Add to the queue | Drag from either panel onto the queue, or double-click a file |
| Several files | Ctrl/Shift-click, then drag any selected row |
| Whole folders | Drag the folder; its contents are queued recursively |
| From your file manager | Drop files on the remote panel or the queue |
| Menu | Right-click a panel for Upload/Download, Refresh and Delete |
| Delete | Right-click a selection in either panel, then Delete... |
| Change folder | Double-click, or type a path and press Enter |
| Stop a transfer | Select it, then Remove / cancel selected (or Delete) |

The queue handles one file at a time. Pause holds it, Retry failed re-queues
failed and cancelled items, and queued items survive a disconnect and continue
after you reconnect.

## Behaviour worth knowing

- **Plain FTP is unencrypted**, including your password. Use SFTP when you can.
  FTPS is not supported.
- **SFTP host keys**: the first connection shows the fingerprint for approval
  and stores it in `~/.config/ketch/known_hosts`. If it later changes, Ketch
  refuses to connect; delete the old line only if the change is legitimate.
- **Host keys are Ketch's own**: `~/.ssh/known_hosts` is not read, so a server
  you already trust in `ssh` is still shown for approval once.
- **Passwords** are never saved or written to the log.
- **Existing files**: just before each file is copied, Ketch checks whether it
  already exists at the destination, including files inside copied folders. If
  it does, you see both files' sizes and dates and choose:

  | Choice | Does |
  |---|---|
  | Overwrite | replace this file |
  | Skip | keep the existing file; the item shows as Skipped |
  | Overwrite all | replace every existing file in the rest of the queue |
  | Skip all | keep every existing file in the rest of the queue |
  | Overwrite all if newer | for the rest of the queue, replace only files older than the one being copied |

  Closing the question, Esc or Enter means Skip. An "all" answer lasts until the
  queue empties; the next copy asks again. While a question waits, that
  connection's transfers wait too, but browsing keeps working.
- **Dates for "if newer"**: a copied file gets the time it was copied, not the
  original's date. FTP servers without the `MDTM` command and without `MLSD`
  may only give a date without a time for older files; when Ketch can't
  compare two dates, it asks instead of guessing.
- **Downloads** go to `name.part` and are renamed on success, so a failure never
  damages an existing file. **Uploads** write directly, so a cancelled upload
  leaves a partial file on the server.
- Transfers don't resume from the middle of a file; a resumed item starts over.
- Empty folders are not created on upload. Symlinked remote folders are skipped
  during recursive downloads, and local symlinks during recursive uploads.
- File names that aren't valid UTF-8 are not shown.
- FTP uses passive mode and binary transfers only.
- **Deleting is permanent**: nothing goes to a trash folder. You confirm first
  and Enter means Cancel. Folders go with everything inside them, while a
  symlink is removed as a link, so what it points to is never touched. If an item
  can't be deleted, the rest still is, and you get a warning.
- Queued transfers aren't changed by a delete: a pending upload of a deleted
  local file fails, and an upload already running can recreate a deleted folder.

## Layout

    src/main.c     ketch: window, panels, queue, drag and drop
    src/connections.c  ketch: connection manager dialog
    src/tui.c      ketch-tui: the whole terminal interface
    src/engine.c   shared: connecting, listings, transfers, deletes, and the
                   worker threads that run them
    src/hosts.c    shared: saved hosts (connections.ini) and their checks
    src/ftp.c      FTP client
    src/sftp.c     SFTP via libssh2, host key pinning
    src/session.c  shared networking helpers
    src/proto.h    interface both protocols implement
    data/          desktop file and icons (run data/embed_icons.py after
                   changing one, to update src/icon_data.h)
    tests/         test servers (fixtures only, never expose them), protocol
                   and key login tests, and an X11 input helper

Each connection uses two sessions with their own threads, one for browsing and
one for transfers, so the interface stays usable during a transfer. The engine
reports to whichever interface is running through a small set of callbacks in
`src/engine.h`.

## Protocol tests

    make proto_test
    mkdir -p /tmp/ftproot/sub /tmp/work
    head -c 20000000 /dev/urandom > /tmp/ftproot/big.bin
    printf hello > "/tmp/ftproot/name with  spaces.txt"
    echo in > /tmp/ftproot/sub/inner.txt
    ln -s sub /tmp/ftproot/linkdir
    python3 tests/ftp_server.py /tmp/ftproot 2121 &
    ./proto_test ftp 2121 /tmp/ftproot /tmp/work

For SFTP, run `tests/sftp_server.py /tmp/ftproot 2222 /tmp/hostkey` (it needs
Python's `cryptography` package) and `./proto_test sftp 2222 /tmp/ftproot /tmp/work`.

Key login scenarios (these also need libssh, for `tests/genkey.py`):

    make key_test
    python3 tests/key_test.py ./key_test /tmp/keywork

## License

MIT. See [LICENSE](LICENSE).
