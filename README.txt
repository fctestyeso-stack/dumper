ue_dumper - automatic offset finder + object/name dumper for UE4 on Android arm64

WHAT IT DOES
After the game loads it, a background thread waits for libUE4.so, then (retrying every 10 s while the engine boots)
finds GNames, GObjects and the UObject offsets by structure, writes Offsets.txt, and runs the full dump.
Output folder (first writable): /storage/emulated/0/Android/data/<package>/files, then the app's internal files dir.
Files: Offsets.txt, ObjectsDump.txt, NamesDump.txt, UEDumper.log (also logcat tag UEDumper).
Scope: chunked TNameEntryArray names (UE <= 4.22). Not found -> the log says so.
Manual override: put a filled ue_dumper.cfg (see ue_dumper.cfg.template) in the output folder.

BUILD (Android NDK r26+, arm64-v8a)
  cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24
  cmake --build build
Result: build/libue_dumper.so

PUT IT IN THE APK (apktool route)
  apktool d game.apk -o game_src
  cp build/libue_dumper.so game_src/lib/arm64-v8a/
  In the smali of the class that loads the engine (search game_src for  const-string ... "UE4"  followed by
  invoke-static {..}, Ljava/lang/System;->loadLibrary(Ljava/lang/String;)V ), add right after it:
      const-string v0, "ue_dumper"
      invoke-static {v0}, Ljava/lang/System;->loadLibrary(Ljava/lang/String;)V
  (use a free register; check .locals.) If the manifest has extractNativeLibs="false", the library still loads from the APK.
  apktool b game_src -o patched.apk
  zipalign -p 4 patched.apk aligned.apk
  apksigner sign --ks your.keystore aligned.apk
  adb install -r aligned.apk
  adb logcat -s UEDumper          # watch progress
  adb pull /storage/emulated/0/Android/data/<package>/files/Offsets.txt

HOST TESTS (x86-64 Linux, fake world, no game)
  g++ -std=c++20 tests/finder_test.cpp -o finder_test -pthread && ./finder_test
  g++ -std=c++20 tests/synthetic_test.cpp -o synthetic_test -pthread && ./synthetic_test

ON-SCREEN PANEL (Android build, UE_DUMPER_UI=ON, default)
A small "UE" button appears top-left; tap it to open the panel (status, offsets table, log, "Run finder + dump").
It draws with Dear ImGui v1.90.9 (CMake downloads it at configure time, so the build machine needs internet)
from a hooked eglSwapBuffers and reads touches from a hooked AInputQueue_getEvent (GOT/PLT import hooks).
Needs the GLES renderer. UEDumper.log lists how many import slots were hooked; 0 means that path is not used.
Build without the panel: add -DUE_DUMPER_UI=OFF
Host test of the hook mechanism: g++ -std=c++20 -fPIC -shared tests/got_lib.cpp -o /tmp/libgot_lib.so &&
  g++ -std=c++20 tests/got_test.cpp -o got_test -ldl && LD_BIND_NOW=1 ./got_test
