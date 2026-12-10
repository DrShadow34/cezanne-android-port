#!/bin/bash
# prints texts with bounds on the K30's screen
. "$(dirname "$0")/../env.sh"   # ADB_SERIAL
adb -s "${ADB_SERIAL:?set ADB_SERIAL in scripts/local.env}" shell 'uiautomator dump /data/local/tmp/ui.xml >/dev/null 2>&1; cat /data/local/tmp/ui.xml' | python3 -c "
import re,sys
for n in re.findall(r'<node [^>]*>',sys.stdin.read()):
    t=re.search(r' text=\"([^\"]*)\"',n).group(1) or re.search(r'content-desc=\"([^\"]*)\"',n).group(1)
    if t: print(t[:80], '|', re.search(r'clickable=\"(\w+)\"',n).group(1), re.search(r'bounds=\"([^\"]*)\"',n).group(1))"
