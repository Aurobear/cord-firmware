#!/usr/bin/env bash
# Keep object files, but regenerate CMake metadata when source locations move.
set -euo pipefail
src=$(realpath -e "${ZEPHYR_BASE:?Source a Zephyr development environment first}")
app=$(realpath -e "${1:?Application source required}")
build=$(realpath -m "${2:?Build directory required}")
python=$(command -v python3)
west=$(command -v west)
board=${BOARD:-frdm_imx95/mimx9596/m7}
export ZEPHYR_BASE="$src"
export ZEPHYR_TOOLCHAIN_VARIANT=${ZEPHYR_TOOLCHAIN_VARIANT:-gnuarmemb}
export GNUARMEMB_TOOLCHAIN_PATH=${GNUARMEMB_TOOLCHAIN_PATH:-/usr}
[[ $build != "$src" && $build != "$app" ]] || exit 1
cd "$src"
if [[ -f $build/CMakeCache.txt ]] && {
    [[ $(sed -n 's/^ZEPHYR_BASE:[^=]*=//p' "$build/CMakeCache.txt") != "$src" ]] ||
    ! grep -Fxq "APPLICATION_SOURCE_DIR:PATH=$app" "$build/CMakeCache.txt";
}; then
    echo 'Source paths changed; regenerating CMake metadata, retaining objects and application sources.'
    cmake --fresh -S "$app" -B "$build" -G Ninja \
        -DBOARD="$board" -DZEPHYR_BASE:PATH="$src" \
        -DZephyr_DIR="$src/share/zephyr-package/cmake" \
        -DPython3_EXECUTABLE="$python"
fi
extra_cmake_args=()
if [[ -n ${FW_SHM_ADDR:-} ]]; then
    extra_cmake_args+=("-DFW_SHM_ADDR=${FW_SHM_ADDR}")
fi
if [[ -n ${FW_SHM_SIZE:-} ]]; then
    extra_cmake_args+=("-DFW_SHM_SIZE=${FW_SHM_SIZE}")
fi
if [[ -n ${CORD_RTOS_MODULE_DIR:-} ]]; then
    extra_cmake_args+=("-DCORD_RTOS_MODULE_DIR=${CORD_RTOS_MODULE_DIR}")
    extra_cmake_args+=("-DCORD_RTOS_ENABLE_CXX=OFF")
    extra_cmake_args+=("-DCORD_RTOS_ENABLE_DRIVERS=OFF")
fi
"$west" build -o=-j"${JOBS:-8}" -b "$board" \
    -d "$build" "$app" -- -DZEPHYR_BASE:PATH="$src" \
    -DZephyr_DIR="$src/share/zephyr-package/cmake" -DPython3_EXECUTABLE="$python" \
    "${extra_cmake_args[@]}"
