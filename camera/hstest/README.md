HsTest: a constrained high-speed recording through Camera2 (the NDK has no
such session), run with app_process as root.

    javac -source 11 -target 11 -cp $L/prebuilts/sdk/current/public/android.jar -d classes HsTest.java
    $L/out/host/linux-x86/bin/d8 --min-api 34 --lib .../android.jar --output . classes/*.class
    adb push classes.dex /data/local/tmp/hstest.dex
    CLASSPATH=/data/local/tmp/hstest.dex app_process /system/bin HsTest 240 1280 720 5 /data/local/tmp/hs.mp4 [video/hevc]

Prints the encoder, the batch size, the frames per second of the clip.
