# Terminal9 Bash plugin loader, API version 1.
[[ ${BASH_VERSION-} ]] || return 0

TERMINAL9_PLUGIN_API_VERSION=1
TERMINAL9_LOADED_PLUGINS=()
_terminal9_plugin_dirs=()
_terminal9_plugin_files=()
[[ -n ${TERMINAL9_RESOURCE_ROOT-} ]] &&
    _terminal9_plugin_dirs+=("$TERMINAL9_RESOURCE_ROOT/plugins")
[[ -n ${TERMINAL9_SOURCE_ROOT-} ]] &&
    _terminal9_plugin_dirs+=("$TERMINAL9_SOURCE_ROOT/plugins")
[[ -n ${TERMINAL9_PLUGIN_DIR-} ]] &&
    _terminal9_plugin_dirs+=("$TERMINAL9_PLUGIN_DIR")
_terminal9_plugin_config=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
_terminal9_plugin_dirs+=("$_terminal9_plugin_config")
_terminal9_plugin_seen_dirs=()

for _terminal9_plugin_dir in "${_terminal9_plugin_dirs[@]}"; do
    [[ -d $_terminal9_plugin_dir ]] || continue
    _terminal9_plugin_duplicate=0
    for _terminal9_plugin_seen_dir in "${_terminal9_plugin_seen_dirs[@]}"; do
        if [[ $_terminal9_plugin_seen_dir == "$_terminal9_plugin_dir" ]]; then
            _terminal9_plugin_duplicate=1
            break
        fi
    done
    (( _terminal9_plugin_duplicate )) && continue
    _terminal9_plugin_seen_dirs+=("$_terminal9_plugin_dir")
    for _terminal9_plugin_file in "$_terminal9_plugin_dir"/*.bash; do
        [[ -f $_terminal9_plugin_file && -r $_terminal9_plugin_file &&
           ! -L $_terminal9_plugin_file ]] || continue
        _terminal9_plugin_files+=("$_terminal9_plugin_file")
    done
done

# A later directory replaces an earlier plugin with the same filename.
for ((_terminal9_plugin_i = 0;
      _terminal9_plugin_i < ${#_terminal9_plugin_files[@]};
      _terminal9_plugin_i++)); do
    _terminal9_plugin_file=${_terminal9_plugin_files[_terminal9_plugin_i]}
    _terminal9_plugin_name=${_terminal9_plugin_file##*/}
    _terminal9_plugin_overridden=0
    for ((_terminal9_plugin_j = _terminal9_plugin_i + 1;
          _terminal9_plugin_j < ${#_terminal9_plugin_files[@]};
          _terminal9_plugin_j++)); do
        if [[ ${_terminal9_plugin_files[_terminal9_plugin_j]##*/} == "$_terminal9_plugin_name" ]]; then
            _terminal9_plugin_overridden=1
            break
        fi
    done
    (( _terminal9_plugin_overridden )) && continue
    if source "$_terminal9_plugin_file"; then
        TERMINAL9_LOADED_PLUGINS+=("$_terminal9_plugin_file")
    else
        printf 'Terminal9: plugin failed to load: %s\n' \
            "$_terminal9_plugin_file" >&2
    fi
done

unset _terminal9_plugin_dirs _terminal9_plugin_config
unset _terminal9_plugin_seen_dirs _terminal9_plugin_seen_dir
unset _terminal9_plugin_duplicate _terminal9_plugin_dir _terminal9_plugin_file
unset _terminal9_plugin_files _terminal9_plugin_i _terminal9_plugin_j
unset _terminal9_plugin_name _terminal9_plugin_overridden

plugin() {
    local source_file destination_dir destination temporary answer loaded_file loaded loaded_index changed=0
    if [[ $# == 2 && $1 == install ]]; then
        source_file=$2
    elif [[ $# == 1 ]]; then
        source_file=$1
    else
        printf 'Usage: plugin <file.bash>\n' >&2
        return 2
    fi
    if [[ $source_file != *.bash || ! -f $source_file ||
          ! -r $source_file || -L $source_file ]]; then
        printf 'Terminal9: expected a readable regular .bash plugin file\n' >&2
        return 2
    fi
    if ! bash -n -- "$source_file"; then
        printf 'Terminal9: plugin has invalid Bash syntax: %s\n' "$source_file" >&2
        return 2
    fi

    destination_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    if [[ -e $destination_dir && ( ! -d $destination_dir || -L $destination_dir ) ]]; then
        printf 'Terminal9: plugin directory is not a regular directory: %s\n' \
            "$destination_dir" >&2
        return 1
    fi
    if [[ ! -d $destination_dir ]]; then
        (umask 077; mkdir -p -- "$destination_dir") || return 1
    fi
    destination=$destination_dir/${source_file##*/}
    if [[ -L $destination || -d $destination ]]; then
        printf 'Terminal9: refusing to replace a symlink or directory: %s\n' \
            "$destination" >&2
        return 1
    fi
    # Deleting a plugin leaves its functions loaded in the current shell.
    # Reinstalling must run the installer even when that path is still active.
    if [[ ! -e $destination ]]; then
        changed=1
    elif ! cmp -s -- "$source_file" "$destination"; then
        changed=1
        read -r -p "Replace persistent plugin ${destination##*/}? [y/N] " answer
        case $answer in
            [yY]|[yY][eE][sS]) ;;
            *) printf 'Plugin installation cancelled.\n'; return 1 ;;
        esac
    fi

    printf 'Terminal9: installing a plugin requires authentication.\n'
    if ! sudo -v; then
        printf 'Terminal9: plugin installation cancelled.\n' >&2
        return 1
    fi

    temporary=$(mktemp "$destination_dir/.terminal9-plugin.XXXXXX") || return 1
    if ! cp -- "$source_file" "$temporary" || ! chmod 600 -- "$temporary" ||
       ! mv -f -- "$temporary" "$destination"; then
        rm -f -- "$temporary"
        printf 'Terminal9: could not install plugin: %s\n' "$destination" >&2
        return 1
    fi
    loaded=0
    for ((loaded_index = 0;
          loaded_index < ${#TERMINAL9_LOADED_PLUGINS[@]};
          loaded_index++)); do
        loaded_file=${TERMINAL9_LOADED_PLUGINS[loaded_index]}
        if [[ $loaded_file == "$destination" ]]; then
            loaded=1
            break
        fi
        if [[ -f $loaded_file && $loaded_file -ef $source_file ]]; then
            TERMINAL9_LOADED_PLUGINS[loaded_index]=$destination
            loaded=1
            break
        fi
    done
    if (( loaded )); then
        # Bundles can have new or missing sidecars with an identical launcher.
        local install_header
        IFS= read -r install_header < "$destination" || :
        if (( changed )) || [[ $install_header == '# terminal9-reload-on-install' ]]; then
            if source "$destination"; then
                printf 'Updated and reloaded plugin: %s\n' "$destination"
            else
                printf 'Plugin was updated but failed to reload: %s\n' \
                    "$destination" >&2
                return 1
            fi
        else
            printf 'Installed persistent copy; plugin was already active in this pane: %s\n' \
                "$destination"
        fi
        return 0
    fi
    if source "$destination"; then
        loaded=0
        for loaded_file in "${TERMINAL9_LOADED_PLUGINS[@]}"; do
            [[ $loaded_file == "$destination" ]] && loaded=1
        done
        (( loaded )) || TERMINAL9_LOADED_PLUGINS+=("$destination")
        printf 'Installed and loaded plugin: %s\n' "$destination"
    else
        printf 'Plugin was installed but returned an error while loading: %s\n' \
            "$destination" >&2
        return 1
    fi
}

list() {
    local persistent_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    local index=0 file status
    if [[ $# != 1 || $1 != plugins ]]; then
        printf 'Usage: list plugins\n' >&2
        return 2
    fi
    if (( ${#TERMINAL9_LOADED_PLUGINS[@]} == 0 )); then
        printf 'No plugins loaded in this pane.\n'
        return 0
    fi
    printf 'Loaded plugins:\n'
    for file in "${TERMINAL9_LOADED_PLUGINS[@]}"; do
        ((index += 1))
        status='loaded'
        case $file in
            "$persistent_dir/"*)
                if [[ -f $file ]]; then status='persistent'; else status='removed'; fi
                ;;
        esac
        printf '%d. %s [%s]\n' "$index" "$file" "$status"
    done
}

_terminal9_plugin_safe_leaf() {
    [[ $1 =~ ^[A-Za-z0-9._-]+$ && $1 != . && $1 != .. ]]
}

delete() {
    local persistent_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    local data_root=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugin-data
    local -a removable=() bundle_files=() bundle_dirs=() data_ids=()
    local file manifest candidate loaded_file is_loaded index=0 selection answer target
    local line header_seen=0 kind value extra path
    if [[ $# != 1 || $1 != plugins ]]; then
        printf 'Usage: delete plugins\n' >&2
        return 2
    fi
    if [[ -L ${persistent_dir%/*} || -L $persistent_dir ||
          ( -e $persistent_dir && ! -d $persistent_dir ) ]]; then
        printf 'Terminal9: refusing an unsafe user plugin directory.\n' >&2
        return 1
    fi
    for file in "$persistent_dir"/*.bash; do
        [[ -f $file && -r $file && ! -L $file ]] || continue
        removable+=("$file")
    done
    for manifest in "$persistent_dir"/*.bash.manifest; do
        [[ -f $manifest && -r $manifest && ! -L $manifest ]] || continue
        candidate=${manifest%.manifest}
        [[ -f $candidate && ! -L $candidate ]] && continue
        removable+=("$candidate")
    done
    if (( ${#removable[@]} == 0 )); then
        printf 'No persistent user plugins found.\n'
        return 0
    fi
    printf 'Persistent plugins:\n'
    for file in "${removable[@]}"; do
        ((index += 1))
        is_loaded=0
        for loaded_file in "${TERMINAL9_LOADED_PLUGINS[@]}"; do
            [[ $loaded_file == "$file" ]] && is_loaded=1
        done
        if (( is_loaded )); then
            printf '%d. %s [loaded]\n' "$index" "${file##*/}"
        else
            printf '%d. %s [not loaded in this pane]\n' "$index" "${file##*/}"
        fi
        [[ -f $file.manifest ]] &&
            printf '   Registered bundle files/data will also be deleted.\n'
    done
    read -r -p 'Plugin number to delete (Enter to cancel): ' selection
    [[ -n $selection ]] || return 0
    if [[ ! $selection =~ ^[0-9]+$ ]]; then
        printf 'Invalid plugin number.\n' >&2
        return 2
    fi
    selection=$((10#$selection))
    if (( selection < 1 || selection > ${#removable[@]} )); then
        printf 'Plugin number out of range.\n' >&2
        return 2
    fi
    target=${removable[selection - 1]}
    if [[ -L $target || ( -e $target && ! -f $target ) ]]; then
        printf 'Terminal9: refusing an unsafe plugin launcher: %s\n' "$target" >&2
        return 1
    fi
    manifest=$target.manifest
    bundle_files=()
    bundle_dirs=()
    data_ids=()

    if [[ -L $manifest ]]; then
        printf 'Terminal9: refusing a symlink cleanup manifest: %s\n' \
            "$manifest" >&2
        return 1
    fi
    if [[ -e $manifest ]]; then
        if [[ ! -f $manifest || ! -r $manifest ]]; then
            printf 'Terminal9: invalid cleanup manifest: %s\n' "$manifest" >&2
            return 1
        fi
        while IFS= read -r line || [[ -n $line ]]; do
            if (( ! header_seen )); then
                [[ $line == terminal9-plugin-cleanup-v1 ]] || {
                    printf 'Terminal9: unsupported cleanup manifest: %s\n' \
                        "$manifest" >&2
                    return 1
                }
                header_seen=1
                continue
            fi
            [[ -z $line || $line == \#* ]] && continue
            kind=
            value=
            extra=
            read -r kind value extra <<< "$line"
            if [[ -z $value || -n $extra ]] ||
               ! _terminal9_plugin_safe_leaf "$value"; then
                printf 'Terminal9: unsafe cleanup entry in %s\n' "$manifest" >&2
                return 1
            fi
            case $kind in
                file) bundle_files+=("$value") ;;
                dir) bundle_dirs+=("$value") ;;
                data) data_ids+=("$value") ;;
                *)
                    printf 'Terminal9: unknown cleanup entry in %s\n' \
                        "$manifest" >&2
                    return 1
                    ;;
            esac
        done < "$manifest"
        if (( ! header_seen )); then
            printf 'Terminal9: empty cleanup manifest: %s\n' "$manifest" >&2
            return 1
        fi
    elif [[ ${target##*/} == clientweb-terminal9.bash ]]; then
        # Clean the known legacy ClientWeb native sidecar when upgrading old installs.
        bundle_files+=(clientweb-native.so)
        data_ids+=(clientweb)
    fi

    for file in "${bundle_files[@]}"; do
        path=$persistent_dir/$file
        if [[ -d $path && ! -L $path ]]; then
            printf 'Terminal9: refusing to delete a directory listed as a file: %s\n' \
                "$path" >&2
            return 1
        fi
    done
    for file in "${bundle_dirs[@]}"; do
        path=$persistent_dir/$file
        if [[ -e $path || -L $path ]] &&
           [[ ! -d $path && ! -L $path ]]; then
            printf 'Terminal9: refusing to delete a non-directory bundle path: %s\n' \
                "$path" >&2
            return 1
        fi
    done
    if (( ${#data_ids[@]} > 0 )) && [[ -L $data_root ]]; then
        printf 'Terminal9: refusing to follow a symlinked plugin-data directory.\n' >&2
        return 1
    fi
    for file in "${data_ids[@]}"; do
        path=$data_root/$file
        if [[ -e $path && ! -d $path && ! -L $path ]]; then
            printf 'Terminal9: refusing a non-directory plugin data path: %s\n' "$path" >&2
            return 1
        fi
    done

    printf 'Files to remove (if present):\n'
    printf '  %s\n' "$target" "$manifest"
    for file in "${bundle_files[@]}" "${bundle_dirs[@]}"; do
        printf '  %s/%s\n' "$persistent_dir" "$file"
    done
    for file in "${data_ids[@]}"; do
        printf '  %s/%s (including saved data)\n' "$data_root" "$file"
    done
    read -r -p "Permanently delete ${target##*/} and its registered files/data? [y/N] " answer
    case $answer in
        [yY]|[yY][eE][sS]) ;;
        *) printf 'Plugin deletion cancelled.\n'; return 1 ;;
    esac
    for file in "${bundle_files[@]}"; do
        path=$persistent_dir/$file
        if [[ -e $path || -L $path ]] && ! rm -f -- "$path"; then
            printf 'Terminal9: could not delete plugin file: %s\n' "$path" >&2
            return 1
        fi
    done
    for file in "${bundle_dirs[@]}"; do
        path=$persistent_dir/$file
        if [[ -e $path || -L $path ]] && ! rm -rf -- "$path"; then
            printf 'Terminal9: could not delete plugin directory: %s\n' "$path" >&2
            return 1
        fi
    done
    for file in "${data_ids[@]}"; do
        path=$data_root/$file
        if [[ -e $path || -L $path ]] && ! rm -rf -- "$path"; then
            printf 'Terminal9: could not delete plugin data: %s\n' "$path" >&2
            return 1
        fi
    done
    [[ ! -e $target && ! -L $target ]] || rm -f -- "$target" || return 1
    [[ ! -e $manifest && ! -L $manifest ]] || rm -f -- "$manifest" || return 1
    printf 'Deleted %s and its registered files/data. Current-shell definitions remain until this pane closes.\n' \
        "${target##*/}"
}

# Plugins installed after this pane started (apt packages, or `plugin` run
# in another pane) do not appear until the plugins directory is rescanned.
# The loader only runs at pane start, so watch the directory's mtime from
# PROMPT_COMMAND and source newly appeared loaders automatically.
_terminal9_plugin_seen_extra=()
_terminal9_plugin_dir_stamp=
_terminal9_plugin_refresh() {
    local dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    local stamp file loaded_file seen
    [[ -d $dir && ! -L $dir ]] || return 0
    stamp=$(stat -c %Y "$dir" 2>/dev/null) || return 0
    [[ $stamp == "$_terminal9_plugin_dir_stamp" ]] && return 0
    _terminal9_plugin_dir_stamp=$stamp
    for file in "$dir"/*.bash; do
        [[ -f $file && -r $file && ! -L $file ]] || continue
        seen=0
        for loaded_file in "${TERMINAL9_LOADED_PLUGINS[@]}" \
                           "${_terminal9_plugin_seen_extra[@]}"; do
            [[ $loaded_file == "$file" ]] && { seen=1; break; }
        done
        (( seen )) && continue
        _terminal9_plugin_seen_extra+=("$file")
        if source "$file"; then
            TERMINAL9_LOADED_PLUGINS+=("$file")
            printf 'Terminal9: loaded plugin: %s\n' "${file##*/}"
        else
            printf 'Terminal9: plugin failed to load: %s\n' "$file" >&2
        fi
    done
}
_terminal9_plugin_refresh

if declare -p PROMPT_COMMAND 2>/dev/null | grep -q '^declare \-a'; then
    PROMPT_COMMAND+=(_terminal9_plugin_refresh)
else
    PROMPT_COMMAND="_terminal9_plugin_refresh${PROMPT_COMMAND:+;$PROMPT_COMMAND}"
fi

reload() {
    if [[ $# != 1 || $1 != plugins ]]; then
        printf 'Usage: reload plugins\n' >&2
        return 2
    fi
    _terminal9_plugin_dir_stamp=
    _terminal9_plugin_refresh
}
