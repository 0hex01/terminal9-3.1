# Terminal9 loads this only for interactive Bash panes.
[[ $- == *i* ]] || return
_terminal9_credit() {
    printf '%s\n' 'Created by 0hex01 * https://terminal9.neocities.org * 0hex01@primarymail.org' >&2
}
_terminal9_credit
unset TERMINAL9_HISTORY_SESSION_ACTIVE TERMINAL9_LEGACY_HISTORY_FILE
_terminal9_legacy=${HISTFILE:-$HOME/.bash_history}
HISTFILE=
if [[ -r ~/.bashrc ]]; then
    source ~/.bashrc
fi
# The auth prompt and line-editor attach can redraw the pane; show the credit
# once more, just above the first prompt, then remove this hook.
_terminal9_credit_once() {
    PROMPT_COMMAND=("${PROMPT_COMMAND[@]/_terminal9_credit_once}")
    _terminal9_credit
    unset -f _terminal9_credit_once _terminal9_credit
}
PROMPT_COMMAND+=('_terminal9_credit_once')
unset TERMINAL9_HISTORY_SESSION_ACTIVE TERMINAL9_LEGACY_HISTORY_FILE
_terminal9_history_file=${HISTFILE-}
_terminal9_history_enabled=${HISTFILE+x}
HISTFILE=/dev/null
if [[ ${TERMINAL9_RAM_SESSION:-} == 1 ]]; then
    printf '%s\n' "Terminal9: RAM session; command history stays in this shell's memory and will not be saved." >&2
    if [[ ${TERMINAL9_RAM_ROOT:-} == 1 ]]; then
        printf '%s\n' "Terminal9: network is on; sudo/apt changes apply only to this RAM pane and are discarded on exit." >&2
    fi
elif [[ $_terminal9_history_enabled && $_terminal9_history_file != /dev/null && -o history ]]; then
    _terminal9_legacy_file=${_terminal9_history_file:-$_terminal9_legacy}
    if [[ $_terminal9_legacy_file != /dev/null ]]; then
        case $_terminal9_legacy_file in
            \~/*) _terminal9_legacy_file=$HOME/${_terminal9_legacy_file#\~/} ;;
            /*) ;;
            *) _terminal9_legacy_file=$PWD/$_terminal9_legacy_file ;;
        esac
        export TERMINAL9_LEGACY_HISTORY_FILE=$_terminal9_legacy_file
        if [[ -s $_terminal9_legacy_file ]]; then
            printf '%s\n' 'Terminal9: legacy plaintext history found; authenticate, then run 9history to review and encrypt it.' >&2
        fi
    fi
    source "${BASH_SOURCE[0]%/*}/history.bash"
    _terminal9_history_open "$_terminal9_legacy_file"
fi
unset _terminal9_legacy _terminal9_history_file _terminal9_history_enabled _terminal9_legacy_file

# Format only interactive queries. Preserve raw output for pipes and scripts.
_terminal9_wrap() {
    local width=${COLUMNS:-80}
    [[ $width =~ ^[1-9][0-9]*$ ]] || width=80
    # Kodachi's fold counts bytes and can split a UTF-8 character.
    /usr/bin/python3 -I -c '
import signal, sys, textwrap
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
wrapper = textwrap.TextWrapper(width=int(sys.argv[1]), replace_whitespace=False,
                               drop_whitespace=False, break_on_hyphens=False)
for line in sys.stdin:
    print(wrapper.fill(line.removesuffix("\n")))
' "$width"
}
if ! type -t wrap >/dev/null; then
    function wrap { _terminal9_wrap "$@"; }
fi
_terminal9_package_query() {
    if [[ -t 1 ]]; then
        case "$1:${2-}" in
            apt:search|apt:show|apt:list|apt:policy|apt-cache:search|apt-cache:show|apt-cache:showpkg|apt-cache:policy|dpkg:-l|dpkg:--list)
                ( set -o pipefail; command "$@" | _terminal9_wrap )
                return $?
                ;;
        esac
    fi
    command "$@"
}
if ! declare -F apt >/dev/null; then
    function apt { _terminal9_package_query apt "$@"; }
fi
if ! declare -F apt-cache >/dev/null; then
    function apt-cache { _terminal9_package_query apt-cache "$@"; }
fi
if ! declare -F dpkg >/dev/null; then
    function dpkg { _terminal9_package_query dpkg "$@"; }
fi

_terminal9_plugin_loader="${BASH_SOURCE[0]%/*}/terminal9-plugins.bash"
if [[ -r $_terminal9_plugin_loader ]]; then
    source "$_terminal9_plugin_loader"
fi
unset _terminal9_plugin_loader

# Respect a line editor already initialized by the user's Bash configuration.
declare -F ble-attach >/dev/null && return

# Bundled release: https://github.com/akinomyoga/ble.sh/releases/tag/v0.4.0-devel3
_terminal9_editor="${BASH_SOURCE[0]%/*}/blesh/ble.sh"
# ble.sh uses scratch files while editing history. Never fall back to a
# disk-backed /tmp. The override is scoped to editor setup, not child commands.
_terminal9_run=${XDG_RUNTIME_DIR:-/run/user/$UID}
_terminal9_safe_run() {
    [[ -d $1 && -O $1 && ! -L $1 && -x $1 && -w $1 &&
       $(/usr/bin/stat -c %a -- "$1") == 700 &&
       $(/usr/bin/stat -f -c %T -- "$1") == tmpfs ]]
}
if ! _terminal9_safe_run "$_terminal9_run"; then
    _terminal9_run=/dev/shm/terminal9-$UID
    [[ -d $_terminal9_run ]] || /usr/bin/mkdir -m 700 -- "$_terminal9_run" 2>/dev/null
fi
if [[ -r $_terminal9_editor ]]; then
    # Use VTE's narrow ambiguous characters and the bundled editor's Unicode table.
    if _terminal9_safe_run "$_terminal9_run"; then
        XDG_RUNTIME_DIR=$_terminal9_run source "$_terminal9_editor" --attach=none --norc \
            -o char_width_mode=west -o char_width_version=15.0
    else
        printf '%s\n' 'Terminal9: no private tmpfs for editor history; using Bash readline.' >&2
    fi
fi
unset _terminal9_editor _terminal9_run
unset -f _terminal9_safe_run
# Install after ble.sh defines its own exit function.
# Bash only provides logout in login shells. The VM supervisor watches this shell.
if [[ ${TERMINAL9_KODACHI_HOST:-} == 1 ]]; then
    unset TERMINAL9_KODACHI_HOST
    logout() { builtin exit "$@"; }
elif [[ -n ${TERMINAL9_PANE_SOCKET:-} ]]; then
    # Only the interactive host shell should request guest shutdown.
    _terminal9_host_pid=$BASHPID
    _terminal9_vm_exit() {
        [[ $BASHPID == "$_terminal9_host_pid" && -f $TERMINAL9_PANE_SOCKET.vm ]] || return 1
        command rm -f -- "$TERMINAL9_PANE_SOCKET.vm"
    }
    exit() {
        local status=$?
        _terminal9_vm_exit && return 0
        (( $# )) || set -- "$status"
        if declare -F ble/builtin/exit >/dev/null; then
            ble/builtin/exit "$@"
        else
            builtin exit "$@"
        fi
    }
    logout() { _terminal9_vm_exit || builtin logout "$@"; }
fi

declare -F ble-attach >/dev/null || return

bleopt complete_auto_complete=1 complete_auto_history=1 complete_auto_menu=0
bleopt highlight_syntax= highlight_filename= highlight_variable=
bleopt prompt_eol_mark= exec_errexit_mark= exec_elapsed_mark=
ble-face auto_complete='fg=240'

# Enter submits a complete buffer; unfinished Bash syntax gets another line.
for _terminal9_map in emacs vi_imap; do
    ble-bind -m "$_terminal9_map" -f C-m 'accept-line syntax'
    ble-bind -m "$_terminal9_map" -f RET 'accept-line syntax'
done
unset _terminal9_map
blehook/eval-after-load keymap_emacs 'bleopt keymap_emacs_mode_string_multiline='

# These completion hooks are from the bundled ble.sh release.
ble-import lib/core-complete
_ble_complete_auto_source=(history)

# ble.sh displays the suggestion as a region after the cursor. Moving the
# cursor one character narrows that region and commits the character before it.
function ble/widget/terminal9/accept-history-character {
    if [[ $_ble_complete_ac_type != h ]] || ((_ble_edit_mark != ${#_ble_edit_str})); then
        ble/widget/auto_complete/cancel-default
    elif ((_ble_edit_ind + 1 < _ble_edit_mark)); then
        ((_ble_edit_ind += 1))
    else
        ble/widget/auto_complete/insert
    fi
}

ble-bind -m auto_complete -f right terminal9/accept-history-character
for _terminal9_key in C-f C-e end M-f M-right S-RET S-C-m C-j C-RET; do
    ble-bind -m auto_complete -f "$_terminal9_key" auto_complete/cancel-default
done
unset _terminal9_key
# Only route selection keys to the PTY while ble.sh is editing a command.
blehook PRECMD+='builtin printf "\e]666;vte.ext.terminal9.editor=1\e\\\\" >&2'
blehook PREEXEC+='builtin printf "\e]666;vte.ext.terminal9.editor=0\e\\\\" >&2'
if [[ ${_terminal9_history_in-} ]]; then
    blehook PREEXEC+='_terminal9_history_sync'
fi

# Show the selected history index in ble.sh's right prompt, without appending
# annotation text to the command buffer that Bash will execute.
_terminal9_history_rps1=$bleopt_prompt_rps1
function _terminal9_history_position_prompt {
    local index count
    ble/history/get-index -v index
    ble/history/get-count -v count
    if ((index < count)); then
        bleopt prompt_rps1="$_terminal9_history_rps1 # history line $((index + 1))"
    else
        bleopt prompt_rps1="$_terminal9_history_rps1"
    fi
}
function ble/widget/terminal9/history-prev {
    local status
    ble/widget/backward-line history
    status=$?
    _terminal9_history_position_prompt
    return "$status"
}
function ble/widget/terminal9/history-next {
    local status
    ble/widget/forward-line history
    status=$?
    _terminal9_history_position_prompt
    return "$status"
}
for _terminal9_map in emacs vi_imap; do
    ble-bind -m "$_terminal9_map" -f up '@nomarked terminal9/history-prev'
    ble-bind -m "$_terminal9_map" -f down '@nomarked terminal9/history-next'
done
ble-bind -m emacs -f C-p '@nomarked terminal9/history-prev'
ble-bind -m emacs -f C-n '@nomarked terminal9/history-next'
function _terminal9_history_clear_position_prompt {
    bleopt prompt_rps1="$_terminal9_history_rps1"
}
blehook PRECMD+='_terminal9_history_clear_position_prompt'

# Ask before running a command line that looks like it contains a secret.
# Pressing Enter again on the unchanged buffer is the confirmation; the command
# still will not be saved to encrypted history. Disable with
# TERMINAL9_CONFIRM_SECRETS=0.
ble/function#advice around ble/widget/default/accept-line '
    if [[ ${TERMINAL9_CONFIRM_SECRETS:-1} != 0 ]] &&
       declare -F _terminal9_looks_secret >/dev/null &&
       _terminal9_looks_secret "$_ble_edit_str" &&
       [[ $_ble_edit_str != "${_terminal9_secret_ack-}" ]]; then
        _terminal9_secret_ack=$_ble_edit_str
        ble/widget/print "Terminal9: command looks like it may contain a secret; press Enter again to run it anyway. It still will not be saved to history."
        ble/widget/bell
        ADVICE_EXIT=0
        return 0
    fi
    _terminal9_secret_ack=
    ble/function#advice/do
'

ble-attach
