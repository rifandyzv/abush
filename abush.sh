# Source this file from ~/.bashrc or ~/.zshrc.
abush() {
    if [ "$#" -eq 1 ]; then
        command ssh -e '~' -t -- "$1" 'exec "$HOME/.local/bin/abush" attach'
    elif [ "$#" -eq 2 ] && [ "$2" = history ]; then
        command ssh -T -- "$1" 'exec "$HOME/.local/bin/abush" history'
    else
        printf '%s\n' 'usage: abush HOST [history]' >&2
        return 2
    fi
}
