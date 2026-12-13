#!/usr/bin/env bash
# Show QQ's login QR code in the terminal: docker exec -it <container> neronet-login-qr
# Scan it from the phone (screenshot, then QQ 扫一扫 → 相册 on the bot account). Ends once NeroNet is
# attached; the code is refreshed when it expires. Options: --timeout SECONDS (default 600).
exec /opt/neronet/NeroNet/node /opt/neronet/NeroNet/app/index.mjs login-qr --home /data/bot --profile /data/deployment.json "$@"
