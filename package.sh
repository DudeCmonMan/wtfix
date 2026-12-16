#!/bin/sh
# Builds and zips a release into dist/, laid out as the game folder: winmm.dll and wtfix-README.txt next to
# Wartales.exe, everything else in wtfix\. VERSION names it; locally a timestamp, so an open older zip never blocks one.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SDK=${DLSS_SDK:-$HERE/sdk}
FSR_SDK=${FSR_SDK:-$HERE/fsr-sdk}
export VERSION=${VERSION:-$(date +%Y%m%d-%H%M%S)}
sh "$HERE/build.sh"
STAGE=$HERE/dist/.stage_$VERSION
mkdir -p "$STAGE/wtfix/dll" "$STAGE/wtfix/licenses"
cp "$HERE/build/winmm.dll" "$STAGE/"
cp "$HERE/build/wtfix.hdll" "$HERE/build/wtdlss.dll" "$SDK/lib/Windows_x86_64/rel/nvngx_dlss.dll" "$HERE/build/wtfsr.dll" \
  "$STAGE/wtfix/dll/"
cp "$HERE/wtfix.ini" "$STAGE/wtfix/"
cp "$HERE/LICENSE" "$STAGE/wtfix/licenses/wtfix-GPL-3.0.txt"
cp "$HERE/LICENSE-EXCEPTION" "$STAGE/wtfix/licenses/wtfix-exception.txt"
cp "$HERE/third_party/imgui/LICENSE.txt" "$STAGE/wtfix/licenses/dear-imgui.txt"
cp "$SDK/LICENSE.txt" "$STAGE/wtfix/licenses/nvidia-dlss.txt"
cp "$FSR_SDK/LICENSE.txt" "$STAGE/wtfix/licenses/amd-fidelityfx.txt"
cat > "$STAGE/wtfix-README.txt" <<EOF
wtfix $VERSION for Wartales (Windows, DirectX 11).

Install
- Drag and drop the zip's contents into your Wartales folder
  (in Steam: right-click Wartales > Manage > Browse local files).
- winmm.dll and this file go next to Wartales.exe; everything else goes in its wtfix folder.

Reinstalling or updating: delete the wtfix folder first (keep a copy of wtfix\wtfix.ini if you changed settings).

Settings
- Press [Insert] in game to open the settings panel.
- wtfix\wtfix.ini switches each fix (name=0 turns it off) and holds their settings.
- The first start offers to build a cache of small game files (wtfix\cache, about 370 MB of memory and disk space):
  shorter loads and less stutter, above all on a hard disk. [cache] in wtfix\wtfix.ini limits it or turns it off.
- Each start writes wtfix\logs\wtfix.log: one line per fix, "on" or "OFF" with the reason.
- A game update that changes what a fix patches turns that fix off; the game then runs as it would without it.

Uninstall
- Delete winmm.dll, wtfix-README.txt and the wtfix folder.

Requirements
- DirectX 11 only: started with Steam's "Wartales (OpenGL)" option, the game closes with a message saying so.
- Upscaling replaces the game's TAA, so it needs the game's anti-aliasing on. NVIDIA RTX GPUs get NVIDIA DLSS
  or AMD FSR 3.1 (DLSS by default); other GPUs get FSR.

AMD FSR 3.1 on DirectX 11 is AMD's FidelityFX SDK with metarutaiga's DirectX 11 backend and MapleHinata's fixes,
the port OptiScaler uses.

Licenses: wtfix\licenses.
EOF
ZIP=$HERE/dist/wtfix_$VERSION.zip
(cd "$STAGE" && python -I -m zipfile -c "$ZIP" winmm.dll wtfix-README.txt wtfix)
rm -rf "$STAGE"
echo "packaged: $ZIP"
