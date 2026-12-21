# Loaded only by Terminal9's interactive Bash rc. Nothing privileged opens a
# pathname supplied by the shell, reads a user's history, or runs Terminal9.
_terminal9_history_key() {
    local helper=/usr/libexec/terminal9-network/history-helper token=$1
    # Drop any cached sudo timestamp. Then probe for true NOPASSWD behavior.
    /usr/bin/sudo -K >/dev/null 2>&1 || true
    if /usr/bin/sudo -kn -- "$helper" </dev/null >/dev/null 2>&1; then
        printf '%s\n' 'Terminal9: sudo does not require authentication here; history stays locked.' >&2
        return 1
    fi
    (
        # Let the tty interrupt sudo on Esc, without reading the password ourselves.
        local tty_mode flagdir
        tty_mode=$(/usr/bin/stty -g </dev/tty) || exit 1
        # Flag an in-flight auth prompt so host approval popups stay queued
        # until the password is entered or Esc cancels. The file is keyed by
        # the shell's pid; the monitor ignores flags whose pid is gone.
        flagdir=${XDG_RUNTIME_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}}/terminal9-authwait
        /usr/bin/mkdir -m 700 -p -- "$flagdir" 2>/dev/null &&
            : > "$flagdir/$$" 2>/dev/null || flagdir=
        trap 'rm -f -- "${flagdir:-/nonexistent}/$$" 2>/dev/null; /usr/bin/stty "$tty_mode" </dev/tty' EXIT
        trap 'exit 1' INT TERM HUP
        /usr/bin/stty isig intr '^[' </dev/tty || exit 1
        printf '%s\n' "$token" | /usr/bin/sudo -k -p 'Unlock Terminal9 history (press Esc to cancel; sudo password for %p): ' -- "$helper"
    )
}

# Heuristic mirror of the vault's looks_secret(): used only to warn before a
# command line runs. The vault remains authoritative for what gets saved.
_terminal9_looks_secret() {
    local cmd=${1,,} re
    [[ $cmd == *"-----begin "*private*"key-----"* ]] && return 0
    re='(api[_-]?key|api[_-]?token|access[_-]?(key|token)([_-]?id)?|refresh[_-]?token|auth[_-]?(key|token)|client[_-]?secret|secret[_-]?(access[_-]?key|key|token)|private[_-]?(key|token)|password|passwd|passphrase|authorization|proxy[_-]?authorization|credentials?|cookie|session[_-]?(token|id|key)|csrf[_-]?token|xsrf[_-]?token|personal[_-]?access[_-]?token|token|pat|bearer|jwt|secret)[a-z0-9_]*[[:space:]]*[:=][[:space:]]*[^[:space:],;]'
    [[ $cmd =~ $re ]] && return 0
    re='--(password|passwd|passphrase|token|api[_-]?(key|token)|access[_-]?(key|token)([_-]?id)?|secret[_-]?(access[_-]?(key|string)|key|token)|refresh[_-]?token|session[_-]?token|auth[_-]?token|client[_-]?secret|authorization|credential|bearer|private[_-]?key|cookie)[[:space:]]+[^[:space:]]'
    [[ $cmd =~ $re ]] && return 0
    [[ $cmd == *sshpass*' -p'* ]] && return 0
    re='(mysql|mariadb)[^;]*[[:space:]]-p[^[:space:]]'
    [[ $cmd =~ $re ]] && return 0
    re='(--user(name)?|-u)[[:space:]]+[^:[:space:]]+:[^[:space:]]+'
    [[ $cmd =~ $re ]] && return 0
    re='[a-z][a-z0-9+.-]*://[^/[:space:]:@]+:[^/[:space:]@]+@'
    [[ $cmd =~ $re ]] && return 0
    re='(proxy-)?authorization[[:space:]]*:[[:space:]]*(bearer|basic)[[:space:]]+[^[:space:]]'
    [[ $cmd =~ $re ]] && return 0
    re='gh[pousr]_[a-z0-9]{12}|github_pat_[a-z0-9_]{12}|glpat-[a-z0-9_-]{12}|xox[baprs]-[a-z0-9-]{8}|akia[0-9a-z]{16}|aiza[a-z0-9_-]{30}|ya29\.[a-z0-9_-]{20}|(sk|rk)_(live|test)_[a-z0-9]{12}|sk-[a-z0-9-]{24}|eyj[a-z0-9_-]{8}\.[a-z0-9_-]{8}\.[a-z0-9_-]{8}'
    [[ $cmd =~ $re ]] && return 0
    return 1
}

_terminal9_history_sync() {
    [[ ${_terminal9_history_in-} && -o history ]] || return 0
    local line cmd ack event_number last
    # The history number and entry come from Bash, after HISTIGNORE/HISTCONTROL.
    # A paste or function can add several entries between prompts; send every
    # entry newer than the last synced event, not only the newest one.
    local -a nums=() cmds=()
    local cur_num='' cur_cmd=''
    while IFS= read -r line; do
        if [[ $line =~ ^[[:blank:]]*([0-9]+)[\*\ ][[:blank:]](.*)$ ]]; then
            [[ $cur_num ]] && { nums+=("$cur_num"); cmds+=("$cur_cmd"); }
            cur_num=${BASH_REMATCH[1]}
            cur_cmd=${BASH_REMATCH[2]}
        elif [[ $cur_num ]]; then
            cur_cmd+=$'\n'$line
        fi
    done < <(HISTTIMEFORMAT= builtin history)
    [[ $cur_num ]] && { nums+=("$cur_num"); cmds+=("$cur_cmd"); }
    local last_num=${_terminal9_history_last_num:-0}
    local -a blocked=()
    local i
    for (( i=0; i<${#nums[@]}; i++ )); do
        event_number=${nums[i]}
        (( event_number > last_num )) || continue
        last_num=$event_number
        cmd=${cmds[i]}
        [[ $cmd ]] || continue
        if ! printf '%s\0' "$cmd" >&"$_terminal9_history_in" ||
           ! IFS= read -r -d '' -u "$_terminal9_history_out" ack; then
            printf '%s\n' 'Terminal9: history saving stopped; this shell will not write plaintext.' >&2
            unset _terminal9_history_in
            unset TERMINAL9_HISTORY_SESSION_ACTIVE
            _terminal9_history_last_num=$last_num
            return 0
        elif [[ $ack == S ]]; then
            blocked+=("$event_number")
        fi
    done
    for (( i=${#blocked[@]}-1; i>=0; i-- )); do
        history -d "${blocked[i]}"
    done
    # Deletions renumber the list; resync the marker from the current tail.
    last=$(HISTTIMEFORMAT= builtin history 1)
    [[ $last =~ ^[[:blank:]]*([0-9]+) ]] && last_num=${BASH_REMATCH[1]}
    _terminal9_history_last_num=$last_num
    return 0
}

_terminal9_history_load() {
    local legacy=$1 entry last history_size history_count=0 target
    local had_histcontrol=${HISTCONTROL+x} old_histcontrol=${HISTCONTROL-}
    local had_histignore=${HISTIGNORE+x} old_histignore=${HISTIGNORE-}
    shift
    history_size=${HISTSIZE:-500}
    HISTSIZE=-1 HISTCONTROL= HISTIGNORE=
    builtin history -c
    if [[ -f $legacy && -r $legacy && ! -L $legacy && -O $legacy ]]; then
        local legacy_stat legacy_links legacy_size
        legacy_stat=$(/usr/bin/stat -c '%h %s' -- "$legacy" 2>/dev/null)
        read -r legacy_links legacy_size <<< "$legacy_stat"
        if [[ $legacy_links == 1 && $legacy_size =~ ^[0-9]+$ ]] &&
           ((legacy_size <= 16777216)); then
            builtin history -r "$legacy"
        fi
    fi
    for entry in "$@"; do
        [[ $entry ]] && builtin history -s -- "$entry"
    done
    last=$(HISTTIMEFORMAT= builtin history 1; printf .)
    last=${last%$'\n.'}
    if [[ $last =~ ^[[:blank:]]*([0-9]+)[*[:blank:]]+[[:blank:]] ]]; then
        history_count=${BASH_REMATCH[1]}
    fi
    target=$((history_count + 10000))
    if [[ $history_size =~ ^[0-9]+$ ]] && ((history_size < target)); then
        history_size=$target
    fi
    HISTSIZE=$history_size
    if [[ $had_histcontrol ]]; then HISTCONTROL=$old_histcontrol; else unset HISTCONTROL; fi
    if [[ $had_histignore ]]; then HISTIGNORE=$old_histignore; else unset HISTIGNORE; fi
}

_terminal9_history_open() {
    local legacy=$1 entry
    [[ -x ${TERMINAL9_HISTORY_BIN-} && -t 0 ]] || return 0
    printf '%s\n' 'Terminal9: authenticate to recall and save history. Press Esc at the password prompt for a memory-only session.' >&2
    if [[ -n ${TERMINAL9_MODE_SOCK:-} ]] &&
       command -v terminal9-networkctl >/dev/null 2>&1 &&
       [[ $(terminal9-networkctl status 2>/dev/null) == *enabled* ]]; then
        printf '%s\n' 'Terminal9: per-connection approval is on; run terminal9-networkctl disable to turn it off.' >&2
    fi
    coproc T9_VAULT { exec "$TERMINAL9_HISTORY_BIN" --history-session; }
    _terminal9_history_out=${T9_VAULT[0]} _terminal9_history_in=${T9_VAULT[1]}
    # Run sudo in the foreground so it can authenticate on the controlling TTY.
    local token
    if ! IFS= read -ru "$_terminal9_history_out" token || ! _terminal9_history_key "$token" ||
       ! printf '!' >&"$_terminal9_history_in"; then
        unset token
        exec {_terminal9_history_in}>&- {_terminal9_history_out}<&-
        unset _terminal9_history_in _terminal9_history_out
        _terminal9_history_load "$legacy"
        printf '%s\n' 'Terminal9: memory-only session; legacy history is RAM-only if available, encrypted history remains locked, and new commands will not be saved.' >&2
        return 0
    fi
    unset token
    local -a saved=()
    while IFS= read -r -d '' -u "$_terminal9_history_out" entry; do
        if [[ $entry ]]; then saved+=("$entry"); continue; fi
        _terminal9_history_load "$legacy" "${saved[@]}"
        local _last
        _last=$(HISTTIMEFORMAT= builtin history 1)
        [[ $_last =~ ^[[:blank:]]*([0-9]+) ]] && _terminal9_history_last_num=${BASH_REMATCH[1]}
        PROMPT_COMMAND+=('_terminal9_history_sync')
        export TERMINAL9_HISTORY_SESSION_ACTIVE=1
        return 0
    done
    exec {_terminal9_history_out}<&- {_terminal9_history_in}>&-
    unset _terminal9_history_in _terminal9_history_out
    return 0
}
