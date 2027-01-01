#!/bin/sh
# Host checks of the QcomIris parts that run without hardware: the pinned buffer calculator through the shim, and every other
# host test under tests/. Usage: tools/check.sh
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
python3 "$root/tools/fetch-sources.py"
out="$root/out/host"
mkdir -p "$out"
iris="$root/deps/linux/drivers/media/platform/qcom/iris"
# Locate the ArmSmmu4K kit (standalone org/ArmSmmu4K or UniXNU/kits/ArmSmmu4K).
if [ -n "${ARM_SMMU_4K_DIR:-}" ]; then
    kit="$ARM_SMMU_4K_DIR"
elif [ -f "$root/../ArmSmmu4K/ArmSmmu4KLive.h" ]; then
    kit="$root/../ArmSmmu4K"
elif [ -f "$root/../UniXNU/kits/ArmSmmu4K/ArmSmmu4KLive.h" ]; then
    kit="$root/../UniXNU/kits/ArmSmmu4K"
else
    kit="$root/../../../UniXNU/kits/ArmSmmu4K"
fi
[ -f "$kit/ArmSmmu4KLive.h" ] || { echo "ArmSmmu4K kit missing: $kit (set ARM_SMMU_4K_DIR)" >&2; exit 1; }
flags="-std=gnu11 -O1 -g -Wall -Werror -fsanitize=address,undefined -I$root/shim -I$root/include -I$iris -I$kit"
clang $flags "$iris/iris_vpu_buffer.c" "$root/src/IrisBuffers.c" "$root/tests/buffers_host.c" -o "$out/buffers"
"$out/buffers"
for test in "$root"/tests/*_host.c; do
    name=$(basename "$test" .c)
    [ "$name" = buffers_host ] && continue
    extra=$(sed -n 's#^/\* sources: \(.*\) \*/$#\1#p' "$test")
    sources=""
    for s in $extra; do
        case $s in kit:*) sources="$sources $kit/${s#kit:}" ;; *) sources="$sources $root/$s" ;; esac
    done
    clang $flags -I"$root/src" $sources "$test" -o "$out/$name"
    "$out/$name"
done
# The decoder device (kernel/IrisMedia.cpp) against stand-ins for the kernel, the board and the session.
clang++ -std=gnu++20 -O1 -g -Wall -Werror -Wno-unused-function -fsanitize=address,undefined -I"$root/tests/kernel-stub" -I"$root/include" \
    -I"$root/kernel" -I"$root/shim" -I"$iris" "$root/kernel/IrisMedia.cpp" "$root/tests/media_host.cpp" -o "$out/media_host"
"$out/media_host"
# Heap-allocated session/ring tables mode (QCOM_IRIS_HEAP_TABLES) on the decoder device.
clang++ -std=gnu++20 -O1 -g -Wall -Werror -Wno-unused-function -fsanitize=address,undefined -DQCOM_IRIS_HEAP_TABLES=1 \
    -I"$root/tests/kernel-stub" -I"$root/include" -I"$root/kernel" -I"$root/shim" -I"$iris" \
    "$root/kernel/IrisMedia.cpp" "$root/tests/media_host.cpp" -o "$out/media_host_heap"
"$out/media_host_heap"
# Encoder + heap-tables session and full-stack VtHost + IrisMedia + IrisSession + IrisBuffers ASan+UBSan suite.
clang $flags -DQCOM_IRIS_ENABLE_ENCODER=1 -I"$root/src" "$root/src/IrisSession.c" "$root/src/IrisHfi.c" "$root/src/IrisBuffers.c" \
    "$iris/iris_vpu_buffer.c" "$root/tests/session_host.c" -o "$out/session_host_enc"
"$out/session_host_enc"
vt_cflags="$flags -DQCOM_IRIS_ENABLE_ENCODER=1 -DQCOM_IRIS_HEAP_TABLES=1 -I$root/src"
vt_cxxflags="-std=gnu++20 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-function -fsanitize=address,undefined -DQCOM_IRIS_ENABLE_ENCODER=1 -DQCOM_IRIS_HEAP_TABLES=1 -I$root/tests/vt-stub -I$root/include -I$root/kernel -I$root/shim -I$iris"
clang $vt_cflags -c "$iris/iris_vpu_buffer.c" -o "$out/vt_vpu_buf.o"
clang $vt_cflags -c "$root/src/IrisBuffers.c" -o "$out/vt_buffers.o"
clang $vt_cflags -c "$root/src/IrisHfi.c" -o "$out/vt_hfi.o"
clang $vt_cflags -c "$root/src/IrisSession.c" -o "$out/vt_session.o"
clang++ $vt_cxxflags -c "$root/kernel/IrisMedia.cpp" -o "$out/vt_media.o"
clang++ $vt_cxxflags -c "$root/kernel/VtHost.cpp" -o "$out/vt_host.o"
clang++ $vt_cxxflags -c "$root/tests/vthost_host.cpp" -o "$out/vt_test.o"
clang++ -fsanitize=address,undefined -pthread "$out/vt_vpu_buf.o" "$out/vt_buffers.o" "$out/vt_hfi.o" "$out/vt_session.o" \
    "$out/vt_media.o" "$out/vt_host.o" "$out/vt_test.o" -o "$out/vthost_host"
"$out/vthost_host"
# The board's encode test, when this component lies in the board's repository.
if [ -f "$root/../../package/VideoEncodeTest.cpp" ]; then
    clang++ $vt_cxxflags -c "$root/tests/encode_test_host.cpp" -o "$out/encode_test.o"
    clang++ -fsanitize=address,undefined -pthread "$out/vt_vpu_buf.o" "$out/vt_buffers.o" "$out/vt_hfi.o" "$out/vt_session.o" \
        "$out/vt_media.o" "$out/vt_host.o" "$out/encode_test.o" -o "$out/encode_test_host"
    "$out/encode_test_host"
fi
