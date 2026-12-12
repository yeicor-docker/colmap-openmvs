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

    local fps="${EXTRACT_KEYFRAMES_FPS:-2}"
    if ! [[ "$fps" =~ ^([0-9]+([.][0-9]+)?|[0-9]+/[0-9]+)$ ]]; then
        log_err "Invalid EXTRACT_KEYFRAMES_FPS='$fps' (expected a positive number)"
        return 1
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
        # OpenMVS no longer ships its ExtractKeyframes tool, so sample frames
        # with ffmpeg at a fixed rate instead.
        local temp_dir="${WORK_DIR}/tmp/keyframes/${video_name}"
        rm -rf "$temp_dir"
        mkdir -p "$temp_dir"

        log "Extracting keyframes from: $basename (${fps} fps)"
        if ! ffmpeg -hide_banner -loglevel error -nostdin -i "$video" \
                -an -vf "fps=${fps}" -q:v 2 \
                "${temp_dir}/frame_%06d.jpg"; then
            log_err "  failed to extract frames from: $basename"
            rm -rf "$temp_dir"
            return 1
        fi

        # Rename extracted frames to the pipeline naming convention.
        local frame_idx=1
        while IFS= read -r -d '' frame; do
            local dest_name="${video_name}_frame_$(printf '%06d' "$frame_idx")"
            log "  copying: ${dest_name}.jpg"
            cp "$frame" "${IMAGES_DIR}/${dest_name}.jpg"
            ((frame_idx++))
        done < <(find "$temp_dir" -type f -name '*.jpg' -print0 | sort -z)

        # Cleanup temporary extraction directory
        rm -rf "$temp_dir"

        if [[ $frame_idx -eq 1 ]]; then
            log_err "  no frames extracted from: $basename"
            return 1
        fi

        log "  → extracted $((frame_idx-1)) frames from: $basename"
    done

    if [[ "${EXTRACT_KEYFRAMES_REMOVE_VIDEOS:-false}" == "true" ]]; then
        log "Removing processed video files from: $videos_dir"
        rm -f "${video_files[@]}"
    fi

    touch "${WORK_DIR}/.keyframes_extracted.done"
}
