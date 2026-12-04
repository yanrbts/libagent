# syntax=docker/dockerfile:1.7
FROM kalilinux/kali-rolling

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        bash \
        ca-certificates \
        curl \
        dnsutils \
        iproute2 \
        iputils-ping \
        jq \
        dirb \
        gobuster \
        nikto \
        mcp-kali-server \
        sqlmap \
        netcat-openbsd \
        nmap \
        python3 \
        python3-pip \
        socat \
        tcpdump \
    && apt-get autoremove -y \
    && apt-get clean \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /work
CMD ["/bin/bash"]