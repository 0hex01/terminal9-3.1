# Terminal9 plugin shell init: source this from a plugin-provided
# interactive Bash shell (embedded terminals in native-plugin windows,
# for example) to get the same history semantics as a Terminal9 pane.
#
# The history vault prompt appears at shell start: authenticating unlocks
# encrypted recall and saving, and pressing Esc at the password prompt
# gives a memory-only session. HISTFILE is pinned to /dev/null either
# way — the vault is the only persistence path, so a cancelled prompt
# leaves nothing on disk. TERMINAL9_PLUGIN_VAULT marks that pinning so
# the plugin can keep it on later rc changes.
[[ $- == *i* ]] || return 0
if [[ ${TERMINAL9_RAM_SESSION:-} == 1 ]]; then
    printf '%s\n' "Terminal9: RAM session; command history stays in this shell's memory and will not be saved." >&2
    export TERMINAL9_PLUGIN_VAULT=1
    HISTFILE=/dev/null
elif [[ -o history && -n ${TERMINAL9_HISTORY_BIN:-} && -t 0 ]]; then
    _t9_plugin_legacy=${HISTFILE:-$HOME/.bash_history}
    HISTFILE=/dev/null
    _t9_plugin_hist=${TERMINAL9_RESOURCE_ROOT:-/usr/share/terminal9}/history.bash
    [[ -r $_t9_plugin_hist ]] || _t9_plugin_hist=/usr/share/terminal9/history.bash
    if [[ -r $_t9_plugin_hist ]]; then
        source "$_t9_plugin_hist"
        export TERMINAL9_PLUGIN_VAULT=1
        _terminal9_history_open "$_t9_plugin_legacy"
    else
        HISTFILE=$_t9_plugin_legacy
    fi
    unset _t9_plugin_hist _t9_plugin_legacy
fi
