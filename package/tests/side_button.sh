#!/bin/sh
# Host test of publishLockKeyDelay(), cut out of HidInputProbe.cpp, on a model of the registry.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
sed -n '/^static unsigned lockKeyDelay;/,/^}/p' ../HidInputProbe.cpp > "$out/right.inc"
build() { ${CXX:-c++} -std=c++17 -Wall -Wextra -fsanitize=undefined,address -I"$out" -o "$out/side_button" side_button_host.cpp; }
cp "$out/right.inc" "$out/side_button.inc"; build; "$out/side_button"
plant() {   # NAME SED: a copy with this one change has to fail
    sed "$2" "$out/right.inc" > "$out/side_button.inc"
    if cmp -s "$out/right.inc" "$out/side_button.inc"; then echo "$1: nothing was changed"; exit 1; fi
    build; if "$out/side_button" > "$out/said" 2>&1; then echo "$1: the test does not see it"; exit 1; fi
}
plant too-early 's/ || !(service->getState()&kIOServiceRegisteredState)//'
plant drops-the-others 's/old?OSDictionary::withDictionary(old,old->getCount()+1):OSDictionary::withCapacity(1)/OSDictionary::withCapacity(1)/'
plant over-iOS 's/!old || !old->getObject("LockKeyDelay")/true/'
plant no-switch 's/lockKeyDelay==150 || //'
plant leak 's/OSSafeReleaseNULL(held);//'
echo "side button: ok, and five planted mistakes are seen"
