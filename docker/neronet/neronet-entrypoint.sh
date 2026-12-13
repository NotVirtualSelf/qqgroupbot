#!/usr/bin/env bash
# Container entry point: virtual display, VNC for the login, then NeroNet (which starts QQ).
# A stop of the container (SIGTERM) stops NeroNet normally and then QQ.
set -euo pipefail
PKG=/opt/neronet/NeroNet
BOT=/data/bot
# The data volume must belong to the user the container runs as (uid 1000 by default).
if ! mkdir -p "$HOME" "$BOT" 2>/dev/null || ! chmod 700 /data "$BOT" 2>/dev/null; then
    echo "数据卷 /data 不能由当前用户（uid $(id -u)）写入。请把挂载的宿主机目录交给这个用户（例如 sudo chown -R $(id -u):$(id -g) <宿主机目录>），或用 docker run --user 指定该目录所属的用户。" >&2
    exit 1
fi

# 1. Virtual display.
# The socket of an earlier run of this container would pass the check below at once (audit INST-16).
rm -f /tmp/.X99-lock /tmp/.X11-unix/X99
Xvfb :99 -screen 0 1280x800x24 -nolisten tcp > /data/xvfb.log 2>&1 &
for _ in $(seq 1 50); do [ -e /tmp/.X11-unix/X99 ] && break; sleep 0.1; done
if [ ! -e /tmp/.X11-unix/X99 ]; then
    echo '虚拟显示（Xvfb）没有启动成功，QQ 无法运行。xvfb.log 的最后几行：' >&2
    tail -n 5 /data/xvfb.log >&2 || true
    exit 1
fi

# 2. VNC for logging in to QQ. The password is NERONET_VNC_PASSWORD, or a random one kept in
#    /data/vnc-password.txt (readable only by this user). Set NERONET_VNC=0 to run without VNC.
if [ "${NERONET_VNC:-1}" != 0 ]; then
    if [ -n "${NERONET_VNC_PASSWORD:-}" ]; then printf '%s' "$NERONET_VNC_PASSWORD" > /data/vnc-password.txt
    elif [ ! -s /data/vnc-password.txt ]; then head -c 12 /dev/urandom | base64 | tr -dc 'A-Za-z0-9' | head -c 12 > /data/vnc-password.txt; fi
    chmod 600 /data/vnc-password.txt
    x11vnc -storepasswd "$(cat /data/vnc-password.txt)" /data/home/.vncpass > /dev/null 2>&1
    x11vnc -display :99 -forever -shared -rfbport 5900 -rfbauth /data/home/.vncpass -quiet > /data/x11vnc.log 2>&1 &
    echo "VNC 已在端口 5900 上运行，密码在数据卷的 vnc-password.txt 里。"
fi

# An official QQ download: https, a host of qq.com or gtimg.cn, a .deb path (security audit SUPPLY-06).
qq_deb_url_ok() {
    local host
    host=$(printf '%s\n' "$1" | sed -nE 's|^https://([A-Za-z0-9.-]+)(:443)?/[^?#@]*\.deb([?#][^@]*)?$|\1|p')
    case "$host" in *.qq.com|*.gtimg.cn) return 0 ;; esac
    return 1
}

# 3. QQ: built into the image (Dockerfile), or for the public image (NERONET_QQ_IN_VOLUME=1, see
#    Dockerfile.public) unpacked once into the data volume from the official package: /data/qq.deb,
#    NERONET_QQ_DEB_URL, or QQ's download page. Delete /data/qq to take a newer QQ.
QQ=/opt/QQ/qq
if [ "${NERONET_QQ_IN_VOLUME:-0}" = 1 ]; then
    QQ=/data/qq/opt/QQ/qq
    if [ ! -x "$QQ" ]; then
        arch=$(dpkg --print-architecture)
        deb=/data/qq.deb
        if [ ! -s "$deb" ]; then
            url=${NERONET_QQ_DEB_URL:-}
            if [ -z "$url" ]; then
                key=x64DownloadUrl; [ "$arch" = arm64 ] && key=armDownloadUrl
                url=$(curl -fsSL --connect-timeout 20 https://cdn-go.cn/qq-web/im.qq.com_new/latest/rainbow/linuxConfig.js 2>/dev/null \
                    | grep -o "\"$key\":{[^}]*}" | grep -o '"deb":"[^"]*"' | cut -d'"' -f4 | head -n 1) || true
                # Only an official download address is used (security audit SUPPLY-06).
                qq_deb_url_ok "$url" || url=''
            fi
            if [ -z "$url" ]; then
                echo '无法读取 QQ 官网的 Linux QQ 下载地址。请把官方 deb 放到数据卷里命名为 qq.deb，或设置 NERONET_QQ_DEB_URL，然后重启容器。' >&2
                exit 1
            fi
            echo "正在下载 Linux QQ：$url"
            if ! curl -fL --proto '=https' --proto-redir '=https' --retry 3 --connect-timeout 20 -o "$deb.part" "$url"; then
                rm -f "$deb.part"
                echo '下载 Linux QQ 失败。请把官方 deb 放到数据卷里命名为 qq.deb，或设置 NERONET_QQ_DEB_URL，然后重启容器。' >&2
                exit 1
            fi
            mv "$deb.part" "$deb"
        fi
        if [ "$(dpkg-deb -f "$deb" Package 2>/dev/null)" != linuxqq ] || [ "$(dpkg-deb -f "$deb" Architecture 2>/dev/null)" != "$arch" ]; then
            echo "数据卷里的 qq.deb 不是 $arch 的 Linux QQ 安装包。请换成官方的 $arch deb，然后重启容器。" >&2
            exit 1
        fi
        rm -rf /data/qq.tmp && dpkg-deb -x "$deb" /data/qq.tmp && rm -rf /data/qq && mv /data/qq.tmp /data/qq
        echo "Linux QQ $(dpkg-deb -f "$deb" Version) 已放在数据卷的 qq 目录里。"
    fi
fi

# 4. Deployment profile: the management interface listens on the container's own address (a
#    private address) as well as on loopback, so that a published port reaches it. The first IPv4
#    address: on a Docker network with IPv6 the IPv6 address comes first and the interface then
#    listened on loopback only (GitHub issue #19).
IP=$( { hostname -I 2> /dev/null; hostname -i; } | tr ' ' '\n' | grep -E '^[0-9]+(\.[0-9]+){3}$' | head -n 1 || true)
"$PKG/node" -e '
const fs=require("fs"),[file,ip,qq]=process.argv.slice(1);
const hosts=["127.0.0.1","::1","localhost"];if(/^(10|172\.(1[6-9]|2\d|3[01])|192\.168)\./.test(ip))hosts.push(ip);
fs.writeFileSync(file,JSON.stringify({schema:1,mode:"portable",allowedComputerName:null,qqExecutable:qq,installRoot:"/opt/neronet",homeRoot:"/data",qqArguments:["--no-sandbox"],restartRunningQQ:true,managementHosts:hosts},null,2)+"\n");
const runtime="/data/bot/config/runtime.json";
if(process.env.NERONET_WEBUI_ON_CONTAINER_ADDRESS!=="0"&&hosts.includes(ip)){
 fs.mkdirSync("/data/bot/config",{recursive:true});
 // A file that does not parse is left as it is (NeroNet keeps a damaged one aside itself); a BOM is
 // allowed; the new file replaces the old one whole (audit INST-12).
 let value={};
 if(fs.existsSync(runtime)){try{value=JSON.parse(fs.readFileSync(runtime,"utf8").replace(/^\uFEFF/,""));}catch{value=null;}}
 if(value&&typeof value==="object"&&!Array.isArray(value)&&value.webuiHost!==ip){value.webuiHost=ip;fs.writeFileSync(runtime+".tmp",JSON.stringify(value,null,2)+"\n");fs.renameSync(runtime+".tmp",runtime);}
}' /data/deployment.json "$IP" "$QQ"

# 5. NeroNet. It starts QQ; log in through VNC the first time (tick automatic login).
stopping=0
stop_all() {
    stopping=1
    "$PKG/stop.sh" --home "$BOT" || true
    pkill -TERM -x qq || true
    for _ in $(seq 1 40); do pgrep -x qq > /dev/null || break; sleep 0.5; done
    exit 0
}
trap stop_all TERM INT
rm -f "$BOT/STOP"
# In the background: bash runs the TERM trap only between commands, and the first start may wait
# several minutes for QQ to be identified; `docker stop` then killed the container (audit INST-09).
"$PKG/start.sh" --profile /data/deployment.json --home "$BOT" --wait 0 &
wait $! || true
echo "管理界面：http://$IP:5099（容器内地址；映射端口后用宿主机地址访问）"
# Keep the container in the foreground while the supervisor runs.
while [ "$stopping" = 0 ]; do
    pid=$("$PKG/node" -e 'try{console.log(JSON.parse(require("fs").readFileSync("/data/bot/active-supervisor.json","utf8")).pid)}catch{}')
    if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then echo 'NeroNet 已退出，详情见 /data/bot 中的记录。'; exit 1; fi
    sleep 5 & wait $!
done
