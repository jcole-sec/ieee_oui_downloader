#!/bin/bash
# Builds and checks the program the way it is released: build.sh FOLDER
# Used by the release workflow and, to notice problems early, by the test workflow.
set -euo pipefail

folder=$1
options=(-std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -fstack-protector-strong)
case "$(uname -s)" in
  Linux)
    program=ieee_oui_downloader
    compiler=gcc
    options+=(-D_FORTIFY_SOURCE=2 -fPIE -pie -Wl,-z,relro,-z,now -s)
    libraries=(-lcurl)
    ;;
  Darwin)
    # One program for Apple and Intel processors, using the libcurl that comes with macOS
    program=ieee_oui_downloader-macos
    compiler=clang
    options+=(-D_FORTIFY_SOURCE=2 -arch arm64 -arch x86_64 -mmacosx-version-min=11.0)
    libraries=(-lcurl)
    ;;
  MINGW* | MSYS* | UCRT*)
    # Windows has no libcurl for other programs to use, so it is included. This libcurl uses the
    # encryption and the trusted certificates of Windows.
    program=ieee_oui_downloader.exe
    compiler=gcc
    options+=(-DCURL_STATICLIB -static -s)
    read -ra libraries <<< "$(pkg-config --static --libs libcurl)"
    ;;
  *)
    echo "Unknown system"
    exit 1
    ;;
esac

mkdir -p "$folder"
"$compiler" "${options[@]}" -o "$folder/$program" ieee_oui_downloader.c "${libraries[@]}"

python=python3
if [ "$program" = ieee_oui_downloader.exe ]; then
  python=python
  # Only libraries that are part of Windows may be needed
  needed=$(objdump -p "$folder/$program" | sed -n 's/^\s*DLL Name: //p')
  echo "$needed"
  while read -r library; do
    [[ "$library" == api-ms-win-crt-* ]] || [ -e "$(cygpath -S)/$library" ] || { echo "Not part of Windows: $library"; exit 1; }
  done <<< "$needed"
elif [ "$program" = ieee_oui_downloader-macos ]; then
  lipo "$folder/$program" -verify_arch arm64 x86_64
fi

"$python" tests/test_downloader.py "$folder/$program"

# The tests use an unencrypted local server. This shows that HTTPS works too: the server is
# trusted and answers that the files do not exist.
answers=$("$folder/$program" --dir "$folder" --base-url "https://github.com/$GITHUB_REPOSITORY/missing" 2>&1 || true)
echo "$answers"
[ "$(grep -c 'error: 404' <<< "$answers")" = 5 ]

cd "$folder"
if command -v sha256sum > /dev/null; then
  sha256sum "$program" > "$program.sha256"
else
  shasum -a 256 "$program" > "$program.sha256"
fi
cat "$program.sha256"
