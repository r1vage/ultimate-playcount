#!/usr/bin/env bash
# Builds foo_ultimate_playcount for macOS: the SDK libraries, the component, the unit tests (run), and the
# .fb2k-component package.
#
#   scripts/build-mac.sh            build + test, writes dist/foo_ultimate_playcount.fb2k-component
#   ARCHS="arm64" scripts/build-mac.sh      one architecture only (default: arm64 x86_64)
#   SKIP_TESTS=1 scripts/build-mac.sh
#
# Needs Xcode (or the command line tools), CMake 3.20+ and python3.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
sdk="${FOOBAR2000_SDK_ROOT:-$root/sdk}"
archs="${ARCHS:-arm64 x86_64}"
sdk_build="$root/build-sdk"
build="$root/build-mac"

[[ "$(uname)" == "Darwin" ]] || { echo "This script builds the macOS component and must run on a Mac." >&2; exit 1; }
[[ -f "$sdk/foobar2000/SDK/foobar2000.h" ]] || { echo "foobar2000 SDK not found in $sdk" >&2; exit 1; }

# Builds one SDK Xcode project into $sdk_build/<name>/ and prints the static libraries it made.
build_sdk() {
    local project="$1" name
    name="$(basename "$project" .xcodeproj)"
    xcodebuild -project "$project" -alltargets -configuration Release -quiet \
        ARCHS="$archs" ONLY_ACTIVE_ARCH=NO GCC_PREPROCESSOR_DEFINITIONS="NDEBUG=1" \
        SYMROOT="$sdk_build/$name" OBJROOT="$sdk_build/$name/obj" >&2
    find "$sdk_build/$name" -name '*.a' -not -path '*/obj/*'
}

libs=()
for project in \
    "$sdk/pfc/pfc.xcodeproj" \
    "$sdk/foobar2000/SDK/foobar2000_SDK.xcodeproj" \
    "$sdk/foobar2000/foobar2000_component_client/foobar2000_component_client.xcodeproj" \
    "$sdk/foobar2000/shared/shared.xcodeproj"; do
    while IFS= read -r lib; do libs+=("$lib"); done < <(build_sdk "$project")
done
# Not every component needs the helpers library; build it, but don't stop if it can't be built.
helpers="$sdk/foobar2000/helpers/foobar2000_SDK_helpers.xcodeproj"
if [[ -d "$helpers" ]]; then
    while IFS= read -r lib; do libs+=("$lib"); done < <(build_sdk "$helpers" || true)
fi
[[ ${#libs[@]} -ge 4 ]] || { echo "SDK libraries were not built" >&2; exit 1; }

lib_list="$(IFS=';'; echo "${libs[*]}")"
cmake -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES="${archs// /;}" \
    -DFOOBAR2000_SDK_ROOT="$sdk" -DFOOBAR2000_SDK_LIBRARIES="$lib_list"
cmake --build "$build" --config Release -j "$(sysctl -n hw.ncpu)"

if [[ -z "${SKIP_TESTS:-}" ]]; then
    "$build/core_tests"
fi

mkdir -p "$root/dist"
python3 "$root/scripts/package.py" "$root/dist/foo_ultimate_playcount.fb2k-component" \
    --mac "$build/foo_ultimate_playcount.component"
