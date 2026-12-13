# 基于 NeroNet 官方 Dockerfile 构建：
# 1. 本地自动拉取官方 NeroNet 发行包，规避 ghcr.io 匿名拉取 denied 问题；
# 2. 将官方 Linux QQ 直接安装到镜像内 /opt/QQ，避免宿主机 Btrfs 挂载卷导致的
#    stat() 与 /proc/<pid>/maps 设备号不一致 (NERONET_MODULE_MAPPING_MISMATCH)。
ARG BASE_IMAGE=ubuntu:24.04
FROM ${BASE_IMAGE}
ARG TARGETARCH
ARG NERONET_VERSION=2.3.0
ARG QQ_DEB_URL_AMD64=https://qqdl.gtimg.cn/qqfile/QQNT/9.9.38/beta/005a66c9/linuxqq_3.2.36-55539_amd64.deb
ARG QQ_DEB_URL_ARM64=https://qqdl.gtimg.cn/qqfile/QQNT/9.9.38/beta/005a66c9/linuxqq_3.2.36-55539_arm64.deb

ENV DEBIAN_FRONTEND=noninteractive \
    LANG=zh_CN.UTF-8 \
    LC_ALL=zh_CN.UTF-8 \
    TZ=Asia/Shanghai

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates tzdata locales xvfb x11vnc dbus-x11 fonts-noto-cjk ffmpeg procps curl \
      xdotool imagemagick zbar-tools qrencode \
      libgbm1 libnss3 libxss1 libasound2t64 libgtk-3-0t64 libnotify4 libsecret-1-0 libatk-bridge2.0-0t64 xdg-utils \
      libxtst6 libatspi2.0-0t64 libuuid1 \
 && sed -i 's/^# *zh_CN.UTF-8/zh_CN.UTF-8/' /etc/locale.gen && locale-gen \
 && case "${TARGETARCH}" in \
      amd64|"") QQ_URL="${QQ_DEB_URL_AMD64}" ;; \
      arm64)    QQ_URL="${QQ_DEB_URL_ARM64}" ;; \
      *)        echo "Unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
    esac \
 && curl -fsSL "${QQ_URL}" -o /tmp/qq.deb \
 && apt-get install -y --no-install-recommends /tmp/qq.deb \
 && rm -f /tmp/qq.deb \
 && rm -rf /var/lib/apt/lists/*

RUN (userdel --remove ubuntu 2>/dev/null || true) \
 && useradd --create-home --uid 1000 neronet \
 && mkdir -p /data /opt/neronet && chown neronet:neronet /data \
 && case "${TARGETARCH}" in \
      amd64|"") NN_ARCH="x64" ;; \
      arm64)    NN_ARCH="arm64" ;; \
      *)        echo "Unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
    esac \
 && curl -fsSL "https://github.com/RinkaSK/NeroNet/releases/download/v${NERONET_VERSION}/NeroNet-${NERONET_VERSION}-linux-${NN_ARCH}-with-node.tar.gz" -o /tmp/neronet.tar.gz \
 && tar -xzf /tmp/neronet.tar.gz -C /opt/neronet \
 && mv "/opt/neronet/NeroNet-${NERONET_VERSION}-linux-${NN_ARCH}-with-node" /opt/neronet/NeroNet \
 && rm -f /tmp/neronet.tar.gz \
 && chown -R root:root /opt/neronet/NeroNet

COPY neronet-entrypoint.sh /usr/local/bin/neronet-entrypoint
COPY neronet-login-qr.sh /usr/local/bin/neronet-login-qr
RUN chmod 755 /usr/local/bin/neronet-entrypoint /usr/local/bin/neronet-login-qr \
 && /opt/neronet/NeroNet/scripts/test-neronet.sh > /dev/null

USER neronet
ENV HOME=/data/home DISPLAY=:99
VOLUME ["/data"]
EXPOSE 5099 3000 3001 5900
STOPSIGNAL SIGTERM
HEALTHCHECK --interval=30s --timeout=5s --start-period=5m --retries=3 \
  CMD ["/opt/neronet/NeroNet/node", "-e", "fetch('http://127.0.0.1:5100/').then(r=>process.exit(r.status===200?0:1),()=>process.exit(1))"]
ENTRYPOINT ["/usr/local/bin/neronet-entrypoint"]
