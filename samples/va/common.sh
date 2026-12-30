# Shared by the VA hardware checks and the offline playback generator.
# The caller supplies tmp, samples (for conformance streams), and compare.
supports_profile() {
    local profile=$1 override=${2:-}
    if [[ -n $override ]]; then
        [[ $override == 1 ]]
        return
    fi
    LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        vainfo --display drm --device "$node" 2>/dev/null | grep -w "$profile" >/dev/null
}

check_stream() {
    local input="$samples/$1" base=${5:-$fate_url} format=${6:-} mode=${7:-}
    if [[ ! -f $input ]]; then
        curl -fsSL --max-time 60 "$base/$1" -o "$tmp/sample"
        printf '%s  %s\n' "$4" "$tmp/sample" | sha256sum --check --status
        mkdir -p "$(dirname "$input")"
        mv "$tmp/sample" "$input"
    fi
    printf '%s  %s\n' "$4" "$input" | sha256sum --check --status
    if [[ -n $format || -n $mode ]]; then
        compare "$input" "$2" "$3" "$format" "$mode"
    else
        compare "$input" "$2" "$3"
    fi
}
