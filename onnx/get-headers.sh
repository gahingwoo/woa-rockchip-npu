#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# The ONNX Runtime 1.23.2 C headers rknpu_ep is built against (MIT, Microsoft),
# into the directory named. 1.23 is the first API with plugin providers; a
# library built against it is loaded by every later runtime.
set -eu
out=${1:?usage: get-headers.sh DIR}
base=https://raw.githubusercontent.com/microsoft/onnxruntime/v1.23.2/include/onnxruntime/core/session
mkdir -p "$out"
for f in onnxruntime_c_api.h onnxruntime_ep_c_api.h; do
	[ -f "$out/$f" ] || curl -fsSL --retry 3 -o "$out/$f" "$base/$f"
done
cd "$out"
sha256sum -c - <<'SUMS'
71125e66180a991d65c9bdbad4aa20daaa1f7a48c7a5c0fa5f18f250ac839a02  onnxruntime_c_api.h
b92778f50c36ecdf53d0344e0129a78b306afed653f81bba8a9597e3e6e9546f  onnxruntime_ep_c_api.h
SUMS
