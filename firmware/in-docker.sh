#!/bin/bash
# Build the ESP32-C6 firmware inside the official ESP-IDF Docker image.
# Keeps ESP-IDF setup inside the official Docker image.
set -euo pipefail

IDFVER="${IDFVER:-v5.3.2}"

if [[ -n "${CONTAINER_ENGINE:-}" ]]; then
    ENGINE="${CONTAINER_ENGINE}"
elif command -v docker >/dev/null 2>&1; then
    ENGINE="docker"
elif command -v podman >/dev/null 2>&1; then
    ENGINE="podman"
else
    echo "Neither docker nor podman found in PATH" >&2
    exit 1
fi

# Ensure the host user can write build artifacts.
chmod a+w,g+s,o+t "$(dirname "$0")"

VOLUME_SPEC="$PWD:/project"
DOCKER_ARGS=(
    --rm
    -w /project
    -e HOME=/tmp
)
if [[ "${ENGINE}" == "podman" ]]; then
    VOLUME_SPEC="$PWD:/project:Z"
    DOCKER_ARGS+=(-v "${VOLUME_SPEC}" --userns=keep-id)
else
    DOCKER_ARGS+=(-v "${VOLUME_SPEC}" -u "${UID}")
fi

if [[ -n "${PORT:-}" ]]; then
    DOCKER_ARGS+=(--device "$PORT")
    if [[ "${ENGINE}" == "podman" ]]; then
        DOCKER_ARGS+=(--group-add keep-groups --security-opt label=disable)
    fi
fi

if [[ -n "${ARGB_EUI_SUFFIX:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_EUI_SUFFIX)
fi

if [[ -n "${ARGB_SERIAL_DEBUG:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_SERIAL_DEBUG)
fi

if [[ -n "${ARGB_BACKEND:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_BACKEND)
fi

if [[ -n "${ARGB_LED_GPIO:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_LED_GPIO)
fi

if [[ -n "${ARGB_LED_COUNT:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_LED_COUNT)
fi

if [[ -n "${ARGB_ENDPOINT_COUNT:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_ENDPOINT_COUNT)
fi

if [[ -n "${ARGB_ENDPOINT_LED_COUNT:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_ENDPOINT_LED_COUNT)
fi

if [[ -n "${ARGB_COLOR_ORDER:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_COLOR_ORDER)
fi

if [[ -n "${ARGB_LED_CHIPSET:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_LED_CHIPSET)
fi

if [[ -n "${ARGB_RGBW_WHITE_MODE:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_RGBW_WHITE_MODE)
fi

if [[ -n "${ARGB_RGBW_WHITE_TEMP:-}" ]]; then
    DOCKER_ARGS+=(-e ARGB_RGBW_WHITE_TEMP)
fi

for ARG_NAME in \
    ARGB_COLOR_CORRECTION_ENABLED \
    ARGB_COLOR_CORRECTION \
    ARGB_COLOR_TEMPERATURE \
    ARGB_COLOR_CORRECTION_R \
    ARGB_COLOR_CORRECTION_G \
    ARGB_COLOR_CORRECTION_B \
    ARGB_COLOR_TEMPERATURE_R \
    ARGB_COLOR_TEMPERATURE_G \
    ARGB_COLOR_TEMPERATURE_B \
    ARGB_COLOR_GAIN_R \
    ARGB_COLOR_GAIN_G \
    ARGB_COLOR_GAIN_B \
    ARGB_COLOR_GAMMA_R \
    ARGB_COLOR_GAMMA_G \
    ARGB_COLOR_GAMMA_B; do
    if [[ -n "${!ARG_NAME:-}" ]]; then
        DOCKER_ARGS+=(-e "$ARG_NAME")
    fi
done

CMD=("$@")
if [[ "${CMD[0]:-}" == "idf.py" ]]; then
    IDF_DEFINES=(
        "-DARGB_EUI_SUFFIX=${ARGB_EUI_SUFFIX:-FF:FE:05}"
        "-DARGB_SERIAL_DEBUG=${ARGB_SERIAL_DEBUG:-0}"
        "-DARGB_BACKEND=${ARGB_BACKEND:-ARGB_BACKEND_SERIAL_JSON}"
        "-DARGB_LED_GPIO=${ARGB_LED_GPIO:--1}"
        "-DARGB_LED_COUNT=${ARGB_LED_COUNT:-12}"
        "-DARGB_ENDPOINT_COUNT=${ARGB_ENDPOINT_COUNT:-1}"
        "-DARGB_ENDPOINT_LED_COUNT=${ARGB_ENDPOINT_LED_COUNT:-12}"
        "-DARGB_COLOR_ORDER=${ARGB_COLOR_ORDER:-GRB}"
        "-DARGB_LED_CHIPSET=${ARGB_LED_CHIPSET:-AUTO}"
        "-DARGB_RGBW_WHITE_MODE=${ARGB_RGBW_WHITE_MODE:-accurate}"
        "-DARGB_RGBW_WHITE_TEMP=${ARGB_RGBW_WHITE_TEMP:-CW}"
        "-DARGB_COLOR_CORRECTION_ENABLED=${ARGB_COLOR_CORRECTION_ENABLED:-1}"
        "-DARGB_COLOR_CORRECTION=${ARGB_COLOR_CORRECTION:-TypicalLEDStrip}"
        "-DARGB_COLOR_TEMPERATURE=${ARGB_COLOR_TEMPERATURE:-Candle}"
        "-DARGB_COLOR_GAIN_R=${ARGB_COLOR_GAIN_R:-1.0}"
        "-DARGB_COLOR_GAIN_G=${ARGB_COLOR_GAIN_G:-1.0}"
        "-DARGB_COLOR_GAIN_B=${ARGB_COLOR_GAIN_B:-0.7}"
        "-DARGB_COLOR_GAMMA_R=${ARGB_COLOR_GAMMA_R:-1.0}"
        "-DARGB_COLOR_GAMMA_G=${ARGB_COLOR_GAMMA_G:-1.0}"
        "-DARGB_COLOR_GAMMA_B=${ARGB_COLOR_GAMMA_B:-1.0}"
    )
    for ARG_NAME in \
        ARGB_COLOR_CORRECTION_R \
        ARGB_COLOR_CORRECTION_G \
        ARGB_COLOR_CORRECTION_B \
        ARGB_COLOR_TEMPERATURE_R \
        ARGB_COLOR_TEMPERATURE_G \
        ARGB_COLOR_TEMPERATURE_B; do
        if [[ -n "${!ARG_NAME:-}" ]]; then
            IDF_DEFINES+=("-D${ARG_NAME}=${!ARG_NAME}")
        fi
    done
    CMD=("idf.py" "${IDF_DEFINES[@]}" "${CMD[@]:1}")
fi

# Only allocate a TTY when stdin is a terminal (interactive use).
if [[ -t 0 ]]; then
    DOCKER_ARGS+=(-it)
fi

exec "${ENGINE}" run "${DOCKER_ARGS[@]}" "docker.io/espressif/idf:${IDFVER}" "${CMD[@]}"
