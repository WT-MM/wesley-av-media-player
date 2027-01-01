#!/bin/sh
# verify_runtime_test.sh WAM.app FOLDER: --verify-runtime accepts the app as it
# was built, and not a copy in FOLDER that lacks libwam-translation.
set -eu
"$1/Contents/MacOS/WAM" --verify-runtime
rm -rf "$2"
mkdir -p "$2"
cp -R "$1" "$2/WAM.app"
rm "$2/WAM.app/Contents/Frameworks/libwam-translation.dylib"
status=0
said=$("$2/WAM.app/Contents/MacOS/WAM" --verify-runtime 2>&1) || status=$?
rm -rf "$2"
echo "$said"
case "$status $said" in
  "8 "*"libwam-translation.dylib is missing"*) ;;
  *) echo "FAIL: exit $status, and not for the missing library"; exit 1 ;;
esac
