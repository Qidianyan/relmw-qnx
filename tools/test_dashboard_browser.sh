#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 elidot
# test_dashboard_browser.sh [CHROME] - headless-Chrome checks of docs/dashboard.html function paths:
#   1. URL state: ?cond=nominal&arms=single_pass,corr_aware_retry is applied (body data-cond / data-arms);
#   2. invalid params (cond=zzz, arms=bogus) fall back to field / all arms;
#   3. no horizontal page scroll at 390 px (the page is loaded in a 390 px iframe: headless Chrome clamps windows
#      to >= 500 px, an iframe does not);
#   4. a 390x844 screenshot can be taken;
#   5. at 1440 and 1280 px no table is clipped inside its scroll box and no KPI line overflows its card
#      (the page reports this itself in body data-clipped-tables / data-kpi-overflow).
set -u
DIR=$(cd "$(dirname "$0")/.." && pwd)
PAGE=$DIR/docs/dashboard.html
CH=${1:-$(command -v google-chrome || command -v chromium || command -v chromium-browser || true)}
if [ -z "$CH" ] || [ ! -x "$CH" ]; then
  CH=$(python3 -c '
import glob, os
pats = [
    os.path.expanduser("~/Library/Caches/ms-playwright/chromium-*/chrome-mac*/Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing"),
    os.path.expanduser("~/.cache/ms-playwright/chromium-*/chrome-linux*/chrome"),
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
]
for pat in pats:
    hits = sorted(glob.glob(pat))
    if hits and os.access(hits[0], os.X_OK):
        print(hits[0])
        break
' 2>/dev/null)
fi
[ -n "$CH" ] && [ -x "$CH" ] || { echo "test_dashboard_browser: SKIP (no chrome/playwright chromium)"; exit 0; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "test_dashboard_browser: FAIL: $*" >&2; exit 1; }
run() {
  if command -v timeout >/dev/null 2>&1; then
    timeout 60 "$CH" --headless=new --no-sandbox --disable-gpu "$@" 2>/dev/null
  elif command -v gtimeout >/dev/null 2>&1; then
    gtimeout 60 "$CH" --headless=new --no-sandbox --disable-gpu "$@" 2>/dev/null
  else
    python3 -c 'import subprocess,sys; sys.exit(subprocess.call(sys.argv[1:], timeout=60))' "$CH" --headless=new --no-sandbox --disable-gpu "$@" 2>/dev/null
  fi
}
body() { run --hide-scrollbars --virtual-time-budget=3000 --allow-file-access-from-files --dump-dom "$1" | grep -o '<body[^>]*>' | head -1; }

b=$(body "file://$PAGE?cond=nominal&arms=single_pass,corr_aware_retry")
echo "$b" | grep -q 'data-cond="nominal"' || fail "cond param not applied: $b"
echo "$b" | grep -q 'data-arms="single_pass,corr_aware_retry"' || fail "arms param not applied: $b"
echo "$b" | grep -q 'data-ready="1"' || fail "page script did not finish: $b"

b=$(body "file://$PAGE?cond=zzz&arms=bogus")
echo "$b" | grep -q 'data-cond="field"' || fail "invalid cond did not fall back to field: $b"
echo "$b" | grep -q 'data-arms="single_pass,naive_retry,corr_aware_retry"' || fail "invalid arms did not fall back: $b"

cat >"$T/frame.html" <<HTML
<!DOCTYPE html><html><body style="margin:0"><iframe id="f" src="file://$PAGE" style="width:390px;height:844px;border:0"></iframe>
<script>
document.getElementById('f').addEventListener('load', function () {
  var d = this.contentDocument.documentElement;
  setTimeout(function () { document.body.setAttribute('data-sw', d.scrollWidth + '/' + d.clientWidth); }, 300);
});
</script></body></html>
HTML
b=$(body "file://$T/frame.html")
sw=$(echo "$b" | sed -n 's/.*data-sw="\([0-9]*\)\/\([0-9]*\)".*/\1 \2/p')
[ -n "$sw" ] || fail "could not measure the 390 px layout: $b"
set -- $sw
[ "$2" -eq 390 ] || fail "iframe viewport is $2 px, expected 390"
[ "$1" -le 390 ] || fail "horizontal scroll at 390 px: scrollWidth=$1"

for w in 1440 1280; do
  b=$(run --hide-scrollbars --window-size=$w,900 --virtual-time-budget=3000 --dump-dom "file://$PAGE" | grep -o '<body[^>]*>' | head -1)
  echo "$b" | grep -q 'data-clipped-tables="0"' || fail "table clipped at $w px: $(echo "$b" | grep -o 'data-clipped-list="[^"]*"')"
  echo "$b" | grep -q 'data-kpi-overflow="0"' || fail "KPI line overflows its card at $w px: $b"
done

run --hide-scrollbars --window-size=390,844 --screenshot="$T/m.png" "file://$PAGE" >/dev/null
[ -s "$T/m.png" ] || fail "screenshot at 390x844 failed"
echo "test_dashboard_browser: OK (URL state, fallback, no horizontal scroll at 390 px: $1/$2, no clipped table or KPI line at 1440/1280, screenshot)"
