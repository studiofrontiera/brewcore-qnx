#!/bin/bash
# Headless install of QNX SDP 8.0 (non-commercial licence) for CI or Codespaces.
# Needs: MYQNX_USER, MYQNX_PASSWORD, QSC_INSTALLER_URL (Linux installer link from
# the QNX Software Center download page). Optional: MYQNX_LICENSE, SDP_BASELINE.
set -euo pipefail
: "${MYQNX_USER:?}" "${MYQNX_PASSWORD:?}" "${QSC_INSTALLER_URL:?}"
SDP_BASELINE="${SDP_BASELINE:-com.qnx.qnx800}"
DEST="${QNX_DEST:-$HOME/qnx800}"
mkdir -p ~/.qnx
cd ~
curl -sS --cookie-jar ~/.qnx/myqnxcookies.auth \
     --form "userlogin=$MYQNX_USER" --form "password=$MYQNX_PASSWORD" --form "UseCookie=1" \
     https://www.qnx.com/account/login.html -o /tmp/qnx_login.html
curl -sS -L --cookie ~/.qnx/myqnxcookies.auth "$QSC_INSTALLER_URL" -o qnx-setup-lin.run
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
