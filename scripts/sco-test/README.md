# Sco: a Bluetooth SCO (HFP voice) link without a call

`adb shell` tool: makes the connected headset the communication device,
plays 440 Hz in half-second bursts to it and prints the level of its
microphone once a second.

Build on the build host (javac of the tree's JDK against
prebuilts/sdk/latest/system/android.jar, then out/host/linux-x86/bin/d8),
push classes.dex as /data/local/tmp/sco.dex and run as root:

    CLASSPATH=/data/local/tmp/sco.dex timeout 40 app_process / Sco 15
