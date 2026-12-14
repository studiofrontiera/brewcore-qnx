#!/bin/bash
# Headless install of QNX SDP 8.0 (non-commercial licence) for CI or Codespaces.
# Needs: MYQNX_USER, MYQNX_PASSWORD. Optional: QSC_INSTALLER_URL, MYQNX_LICENSE, SDP_BASELINE.
set -euo pipefail
: "${MYQNX_USER:?}" "${MYQNX_PASSWORD:?}"
# QNX Software Center 2.0.4 (Linux hosts), published on qnx.com/download (programid 79441)
QSC_INSTALLER_URL="${QSC_INSTALLER_URL:-https://www.qnx.com/download/download/79441/qnx-setup-2.0.4-202501021438-linux.run}"
QSC_MD5="${QSC_MD5:-bca161a97ab3e14189cf8e7c8227fb7d}"
SDP_BASELINE="${SDP_BASELINE:-com.qnx.qnx800}"
DEST="${QNX_DEST:-$HOME/qnx800}"
mkdir -p ~/.qnx
cd ~
curl -sS --cookie-jar ~/.qnx/myqnxcookies.auth \
     --form-string "userlogin=$MYQNX_USER" --form-string "password=$MYQNX_PASSWORD" --form-string "UseCookie=1" \
     https://www.qnx.com/account/login.html -o /tmp/qnx_login.html
curl -sS -L --cookie ~/.qnx/myqnxcookies.auth "$QSC_INSTALLER_URL" -o qnx-setup-lin.run
if ! head -c 4 qnx-setup-lin.run | grep -q "#!"; then echo "Installer download failed (login?)"; head -c 400 qnx-setup-lin.run; exit 1; fi
echo "$QSC_MD5  qnx-setup-lin.run" | md5sum -c -
chmod a+x qnx-setup-lin.run
./qnx-setup-lin.run force-override disable-auto-start agree-to-license-terms ~/qnxinstall
CLT=~/qnxinstall/qnxsoftwarecenter/qnxsoftwarecenter_clt
CRED=(-myqnx.user="$MYQNX_USER" -myqnx.password="$MYQNX_PASSWORD")
if [ -n "${MYQNX_LICENSE:-}" ]; then
  "$CLT" -syncLicenseKeys "${CRED[@]}" -addLicenseKey "$MYQNX_LICENSE" -listLicenseKeys
else
  "$CLT" -syncLicenseKeys "${CRED[@]}" -activateAll -listLicenseKeys
fi
"$CLT" -mirror "${CRED[@]}"
"$CLT" -cleanInstall -destination "$DEST" -installBaseline "$SDP_BASELINE" "${CRED[@]}"
echo "SDP installed in $DEST"
