# abush

The name comes from *abus* in Basa Sunda.

Reopen an interactive shell after closing SSH, losing the network, or rebooting your client. A remote account can run several named sessions, each with its own shell, jobs, screen, and scrollback.

## How it works

The **server** runs the native abush helper and keeps the shell, jobs, and screen alive. The **client** connects with OpenSSH. The optional `abush.sh` wrapper gives Bash and Zsh users the `abush HOST` shortcut.

```text
Local client                              Remote server
------------                              -------------
abush you@server.example.com <-- SSH --> ~/.local/bin/abush attach
                                                    |
                                               Unix socket
                                                    |
                                          abush background helper
                                                    |
                                                   PTY
                                                    |
                                              shell and jobs
```

Each session has its own background helper and shell. The first attachment starts them. Later attachments reconnect to that shell and restore its screen.

## 1. Server setup

Replace `you@server.example.com` with the destination you normally pass to `ssh`. You can use a hostname, IP address, or SSH config alias.

The remote Linux or macOS server needs Git, a C compiler, and `make`. Log in with `ssh you@server.example.com`, then run these commands **on the server**.

```sh
git clone https://github.com/rifandyzv/abush.git
cd abush
make install
```

This installs the helper at `~/.local/bin/abush` for the remote account you logged into. Use that same account for future connections. Return to your local terminal when installation is done.

## 2. Client setup

### Connect directly with SSH

Run this command **on your local machine**. It uses the helper you installed on the server.

```sh
ssh -e '~' -t -- you@server.example.com 'exec "$HOME/.local/bin/abush" attach'
```

You can also log in with normal SSH and then run `~/.local/bin/abush attach` on the server.

### Set up the `abush HOST` shortcut

On your **local machine**, copy `abush.sh` from a local checkout. If you already have a checkout, start there and skip the clone.

```sh
git clone https://github.com/rifandyzv/abush.git
cd abush
mkdir -p "$HOME/.config/abush"
cp abush.sh "$HOME/.config/abush/"
```

Add this line to your local `~/.bashrc` or `~/.zshrc`. Run it in your current terminal to load the shortcut immediately.

```sh
source "$HOME/.config/abush/abush.sh"
```

Connect from your local terminal.

```sh
abush you@server.example.com
```

## Named sessions

An unnamed connection starts `default` when there are no sessions, resumes the only session when there is one, and shows a picker when several are running. In the picker, enter a session number to resume it, `n` to enter a new name, or `q` to cancel.

Open two sessions on the same server from separate local terminals.

```sh
abush you@server.example.com attach work
abush you@server.example.com attach ops
```

Run either command again to resume that session. Names are case-sensitive and must be 1–32 ASCII letters, digits, hyphens, or underscores, starting with a letter or digit.

| Action | Local shell wrapper | On the server after SSH |
| --- | --- | --- |
| Connect or pick a session | `abush HOST` | `abush attach` |
| Start or resume a named session | `abush HOST attach NAME` | `abush attach NAME` |
| List running session names | `abush HOST list` | `abush list` |
| Print a session's scrollback | `abush HOST history NAME` | `abush history NAME` |

Use `attach default` to open the original session directly. `history` without a name reads `default`. After an upgrade, the original running session is still available as `default`.

## Disconnect and reconnect

Type `~.` at the start of a line to disconnect SSH while leaving the abush shell running. Rerun your connection command to reattach. The newest attachment takes over the display and keyboard for that session. Type `exit` inside an abush shell to end its session. Rebooting the remote server ends all running sessions.

## Troubleshooting

### `abush HOST` prints the native helper's usage

Your local shell is invoking the native helper. Source `abush.sh` in that terminal, then run `type abush` to confirm that `abush` resolves to a shell function. You can also use the direct SSH command above.

## Screen and history

On reconnect, the helper displays the current screen, including an app's alternate screen. The display supports common xterm controls used by shells, Vim, and top. It uses a UTF-8 locale and crops or pads the screen on resize, so full-screen apps can redraw at the new size. The terminal model covers common text and control sequences. Advanced terminal features such as clipboard integration and images are outside its scope.

Use `history` to read the most recent 1,000 lines that scrolled off a session's main screen. Use `list` to see the running session names.

```sh
abush you@server.example.com history work | less
```

The remote helper keeps the screen and scrollback in memory. The host's logout policy must permit background user processes to continue after SSH disconnects. Services forwarded over an individual SSH connection, such as an SSH agent or X11, follow that connection's lifetime.

## Development

`abush.sh` is the client shell wrapper. `abush.c` and `terminal.c` build the native helper that runs on the server.

Run `make test` with Python 3. The integration test builds an isolated helper and exercises it through real PTYs. It also covers Vim and `top` when they are installed.
