# Source this file from ~/.bashrc or ~/.zshrc.
abush() {
    local host="${1-}" action="${2-attach}" name="${3-}"
    local remote='exec "$HOME/.local/bin/abush"'
    local alnum=ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789

    case "$#:$action" in
        1:attach|2:attach|3:attach|2:history|3:history|2:list) ;;
        *)
            printf '%s\n' 'usage: abush HOST [attach [NAME] | history [NAME] | list]' >&2
            return 2
            ;;
    esac

    remote="$remote $action"
    if [ "$#" -eq 3 ]; then
        case "$name" in
            ''|[!${alnum}]*|*[!${alnum}_-]*) name='' ;;
        esac
        if [ -z "$name" ] || [ "${#name}" -gt 32 ]; then
            printf '%s\n' 'abush: invalid session name. Use 1-32 ASCII letters, digits, hyphens, or underscores. Start with a letter or digit.' >&2
            return 2
        fi
        remote="$remote $name"
    fi

    if [ "$action" = attach ]; then
        command ssh -e '~' -t -- "$host" "$remote"
    else
        command ssh -T -- "$host" "$remote"
    fi
}
