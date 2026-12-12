# abush

The name comes from *abus* in Basa Sunda.

Reopen the same interactive shell after closing SSH, losing the network, or rebooting your client. Each remote account has one session. A new attachment takes over the existing display and keyboard.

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

The first attachment starts the background helper and its shell. Later connections attach to that same shell and restore its screen.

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

## Disconnect and reconnect

Type `~.` at the start of a line to disconnect SSH while leaving the abush shell running. Rerun your connection command to reattach. Type `exit` inside the abush shell to end the session. Rebooting the remote server starts a fresh session on your next connection.

## Troubleshooting

### `abush HOST` prints `usage: abush attach|history`

Your local shell is invoking the native helper. Source `abush.sh` in that terminal, then run `type abush` to confirm that `abush` resolves to a shell function. You can also use the direct SSH command above.

## Screen and history

On reconnect, the helper displays the current screen, including an app's alternate screen. The display supports common xterm controls used by shells, Vim, and top. It uses a UTF-8 locale and crops or pads the screen on resize, so full-screen apps can redraw at the new size. The terminal model covers common text and control sequences. Advanced terminal features such as clipboard integration and images are outside its scope.

Use `history` to read the most recent 1,000 lines that scrolled off the main screen.

```sh
abush you@server.example.com history | less
```

The remote helper keeps the screen and scrollback in memory. The host's logout policy must permit background user processes to continue after SSH disconnects. Services forwarded over an individual SSH connection, such as an SSH agent or X11, follow that connection's lifetime.

## Development

`abush.sh` is the client shell wrapper. `abush.c` and `terminal.c` build the native helper that runs on the server.

Run `make test` with Python 3. The integration test builds an isolated helper and exercises it through real PTYs. It also covers Vim and `top` when they are installed.
