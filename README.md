# abush

The name comes from *abus* in Basa Sunda.

Reopen the same interactive shell after closing SSH, losing the network, or rebooting your client. Each remote account has one session. A new attachment takes over the existing display and keyboard.

## Setup

Run these commands on the remote Linux or macOS host with a C compiler and make.

    make
    make install

The helper installs to `~/.local/bin/abush`. On your client, copy the wrapper from the checkout.

    mkdir -p "$HOME/.config/abush"
    cp abush.sh "$HOME/.config/abush/"

Add this line to your shell startup file (`~/.bashrc` or `~/.zshrc`).

    source "$HOME/.config/abush/abush.sh"

Open a new shell or source the file now, then connect using your usual SSH host or alias.

    abush workbox

To disconnect while leaving the shell running, type `~.` at the start of a line. Run the same command to reconnect. Use `exit` inside the running shell to end the session.

## Screen and history

On reconnect, the helper displays the current screen, including an app's alternate screen. The display supports common xterm controls used by shells, Vim, and top. It uses a UTF-8 locale and crops or pads the screen on resize, so full-screen apps can redraw at the new size. The terminal model covers common text and control sequences. Advanced terminal features such as clipboard integration and images are outside its scope.

Use `history` to read the most recent 1,000 lines that scrolled off the main screen.

    abush workbox history | less

The remote helper owns the PTY and keeps both the screen and scrollback in memory. The local shell function uses OpenSSH. A reboot of the remote host starts a fresh session. The host's logout policy must permit background user processes to continue after SSH disconnects. Services forwarded over an individual SSH connection, such as an SSH agent or X11, follow that connection's lifetime.

## Development

Run `make test` with Python 3. The integration test builds an isolated helper and exercises it through real PTYs. It also covers Vim and `top` when they are installed.
