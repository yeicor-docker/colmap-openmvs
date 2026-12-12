#!/usr/bin/env bash
DISPLAY_NAME="Extract Keyframes from Videos"
DEPENDENCIES=()
INPUTS=("${WORK_DIR}/videos")
OUTPUTS=("${WORK_DIR}/.keyframes_extracted.done")

run_stage_function() {
    local videos_dir="${WORK_DIR}/videos"
    if [[ ! -d "$videos_dir" ]]; then
        log "videos/ directory not found, nothing to extract"
        touch "${WORK_DIR}/.keyframes_extracted.done"
        return 0
    fi

    # Collect video files (exclude directories)
    local video_files=()
    while IFS= read -r -d '' f; do
        video_files+=("$f")
    done < <(find "$videos_dir" -maxdepth 1 -type f -print0 2>/dev/null || true)

    if [[ ${#video_files[@]} -eq 0 ]]; then
        log "videos/ directory is empty, nothing to extract"
        touch "${WORK_DIR}/.keyframes_extracted.done"
        return 0
    fi

    mkdir -p "${IMAGES_DIR}"

    local video
    for video in "${video_files[@]}"; do
        local basename
        basename=$(basename "$video")
        local video_name="${basename%.*}"

        # Check if frames for this video already exist and are up-to-date
        local video_mtime
        video_mtime=$(stat -c '%Y' "$video")
        local oldest_frame_mtime=9999999999
        local has_frames=0
        for f in "${IMAGES_DIR}/${video_name}_frame_"*; do
            if [[ -f "$f" ]]; then
                has_frames=1
                local mtime
                mtime=$(stat -c '%Y' "$f")
                (( mtime < oldest_frame_mtime )) && oldest_frame_mtime=$mtime
            fi
        done

        if [[ $has_frames -eq 1 ]] && [[ $oldest_frame_mtime -ge $video_mtime ]]; then
            log "⚠ Warning: Frames already up-to-date for: $basename (video unchanged), skipping extraction"
            continue
        fi

        # Extract frames to a temporary directory unique to this video.
        # select_keyframes is the OpenCV replacement for the quality-aware
        # ExtractKeyframes tool that OpenMVS removed with its SfM module in
        # 708bae8: it tracks features between frames, guarantees enough overlap
        # for matching while skipping nearly identical views, and picks the
        # sharpest eligible frame in a short buffer.
        local temp_dir="${WORK_DIR}/tmp/keyframes/${video_name}"
        rm -rf "$temp_dir"
        mkdir -p "$temp_dir"

        log "Extracting keyframes from: $basename (feature overlap)"
        if ! select_keyframes \
                --input "$video" \
                --output-dir "$temp_dir" \
                --prefix "frame" \
                --overlap "${EXTRACT_KEYFRAMES_OVERLAP:-0.85}" \
                --detector "${EXTRACT_KEYFRAMES_DETECTOR:-SIFT}" \
                --max-features "${EXTRACT_KEYFRAMES_MAX_FEATURES:-3000}" \
                --max-dimension "${EXTRACT_KEYFRAMES_MAX_DIMENSION:-1920}" \
                ${EXTRACT_KEYFRAMES_ARGS:-}; then
            log_err "  failed to extract keyframes from: $basename"
            rm -rf "$temp_dir"
            return 1
        fi

        # Publish the new frames only after extraction succeeded, replacing any
        # frames left over from an earlier run of the same video.
        rm -f "${IMAGES_DIR}/${video_name}_frame_"*.jpg
        local frame_idx=1
        while IFS= read -r -d '' frame; do
            local dest_name="${video_name}_frame_$(printf '%06d' "$frame_idx")"
            log "  adding: ${dest_name}.jpg"
            mv "$frame" "${IMAGES_DIR}/${dest_name}.jpg"
            ((frame_idx++))
        done < <(find "$temp_dir" -maxdepth 1 -type f -name '*.jpg' -print0 | sort -z)

        # Cleanup temporary extraction directory
        rm -rf "$temp_dir"

        if [[ $frame_idx -eq 1 ]]; then
            log_err "  no keyframes selected from: $basename"
            return 1
        fi

        log "  → extracted $((frame_idx-1)) keyframes from: $basename"
    done

    if [[ "${EXTRACT_KEYFRAMES_REMOVE_VIDEOS:-false}" == "true" ]]; then
        log "Removing processed video files from: $videos_dir"
        rm -f "${video_files[@]}"
    fi

    touch "${WORK_DIR}/.keyframes_extracted.done"
}
