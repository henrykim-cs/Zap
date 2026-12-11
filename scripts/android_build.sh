#!/usr/bin/env bash
# Cross-compile Zap for Android with the NDK.
#
#   scripts/android_build.sh
#   scripts/android_build.sh --abi x86_64 --out build-android-x86_64
#   scripts/android_build.sh --ndk "$HOME/Library/Android/sdk/ndk/27.2.12479018"
#
# Defaults: arm64-v8a (every current Snapdragon phone), Android API 29 (Android 10)
# as the minimum, output in build-android/. The NDK is taken from --ndk, then
# $ANDROID_NDK_HOME, $ANDROID_NDK_ROOT, $ANDROID_NDK_LATEST_HOME, then the newest
# version under $ANDROID_HOME/ndk, $ANDROID_SDK_ROOT/ndk or ~/Library/Android/sdk/ndk
# (Android Studio on macOS), then Homebrew's android-ndk cask.
#
# Written for the bash 3.2 that ships with macOS as well as Linux.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
abi="arm64-v8a"
api="29"
out=""
ndk=""

usage() {
  echo "usage: $0 [--abi arm64-v8a|x86_64] [--api N] [--out DIR] [--ndk PATH]" >&2
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --abi) abi="${2:?}"; shift 2 ;;
    --api) api="${2:?}"; shift 2 ;;
    --out) out="${2:?}"; shift 2 ;;
    --ndk) ndk="${2:?}"; shift 2 ;;
    -h|--help) usage ;;
    *) usage ;;
  esac
done

case "$abi" in
  arm64-v8a|x86_64) ;;
  *) echo "unsupported ABI '$abi' (use arm64-v8a or x86_64)" >&2; exit 2 ;;
esac
[ -n "$out" ] || out="$root/build-android"
[ "$abi" = "arm64-v8a" ] || [ "$out" != "$root/build-android" ] || out="$root/build-android-$abi"

is_ndk() {
  [ -n "${1:-}" ] && [ -f "$1/build/cmake/android.toolchain.cmake" ]
}

# Newest NDK under an SDK's ndk/ folder (versions look like 27.2.12479018).
newest_in() {
  local dir="$1" v
  [ -d "$dir" ] || return 0
  v="$(ls -1 "$dir" 2>/dev/null | grep -E '^[0-9]+\.[0-9]+\.[0-9]+' | sort -t. -k1,1n -k2,2n -k3,3n | tail -n 1 || true)"
  [ -n "$v" ] && echo "$dir/$v"
  return 0
}

if ! is_ndk "$ndk"; then
  [ -z "$ndk" ] || { echo "no NDK at $ndk (missing build/cmake/android.toolchain.cmake)" >&2; exit 1; }
  for candidate in \
      "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" "${ANDROID_NDK_LATEST_HOME:-}" \
      "$(newest_in "${ANDROID_HOME:-/nonexistent}/ndk")" \
      "$(newest_in "${ANDROID_SDK_ROOT:-/nonexistent}/ndk")" \
      "$(newest_in "$HOME/Library/Android/sdk/ndk")" \
      "$(newest_in "$HOME/Android/Sdk/ndk")" \
      "/opt/homebrew/share/android-ndk" "/usr/local/share/android-ndk"; do
    if is_ndk "$candidate"; then ndk="$candidate"; break; fi
  done
fi
if ! is_ndk "$ndk"; then
  cat >&2 <<'EOF'
Android NDK not found. Install it with one of:
  brew install --cask android-ndk
  Android Studio > Settings > Languages & Frameworks > Android SDK > SDK Tools > NDK (Side by side)
then run this again, or pass --ndk PATH or set ANDROID_NDK_HOME.
EOF
  exit 1
fi

jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
echo "NDK:    $ndk"
echo "target: $abi, Android API $api or later"
echo "output: $out"

cmake -S "$root" -B "$out" \
  -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI="$abi" \
  -DANDROID_PLATFORM="android-$api" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build "$out" -j "$jobs"

echo
echo "Built for Android ($abi):"
for b in tcp_server load_client tests baseline_server linksim; do
  [ -f "$out/$b" ] && echo "  $out/$b"
done
echo "Next: python3 scripts/bench_android.py --build $out"
