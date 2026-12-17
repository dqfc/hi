#!/bin/bash
# Runs in mobile/android with an emulator attached.
set -e
mkdir -p shots
trap 'adb logcat -d > shots/logcat.txt' EXIT
adb install -r app/build/outputs/apk/debug/app-debug.apk
adb install -r app/build/outputs/apk/androidTest/debug/app-debug-androidTest.apk
adb shell am instrument -w network.hi.browser.test/androidx.test.runner.AndroidJUnitRunner | tee shots/test.txt
# The release build is what people install, so look at that one too.
adb install -r out/hi-browser-1.1.0-android.apk
adb shell am start -W -a android.intent.action.VIEW -d hi://forum.hi/
sleep 15
adb exec-out screencap -p > shots/forum.png
adb shell am start -W -a android.intent.action.VIEW -d hi://search.hi/
sleep 8
adb exec-out screencap -p > shots/search.png
grep -q '^OK (1 test)' shots/test.txt
