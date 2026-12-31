# Bash helper for command strings accepted by the Z# toolchain.
# Keep quoted words, including empty arguments, without evaluating shell code.
split_command() {
    local text=$1 word='' quote='' ch next started=0 i
    if [[ -f $text && -x $text ]]; then
        TOOL_COMMAND=("$text")
        return 0
    fi
    TOOL_COMMAND=()
    for ((i=0; i<${#text}; ++i)); do
        ch=${text:i:1}
        if [[ -n $quote ]]; then
            if [[ $ch == "$quote" ]]; then
                quote=''
            elif [[ $quote == '"' && $ch == '\' ]]; then
                next=${text:i+1:1}
                if [[ $next == '"' || $next == '\' ]]; then
                    word+="$next"
                    i=$((i + 1))
                else
                    word+="$ch"
                fi
            else
                word+="$ch"
            fi
        else
            case $ch in
                ' '|$'\t'|$'\r'|$'\n')
                    if (( started )); then
                        TOOL_COMMAND+=("$word")
                        word=''
                        started=0
                    fi
                    ;;
                "'"|'"') quote=$ch; started=1 ;;
                '\')
                    i=$((i + 1))
                    if (( i == ${#text} )); then
                        printf 'Incomplete escape in tool command\n' >&2
                        return 1
                    fi
                    word+=${text:i:1}
                    started=1
                    ;;
                *) word+="$ch"; started=1 ;;
            esac
        fi
    done
    if [[ -n $quote ]]; then
        printf 'Unclosed quote in tool command\n' >&2
        return 1
    fi
    if (( started )); then
        TOOL_COMMAND+=("$word")
    fi
    if [[ -z ${TOOL_COMMAND[0]-} ]]; then
        printf 'Missing executable in tool command\n' >&2
        return 1
    fi
}
