FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates iproute2 iputils-ping traceroute tcpdump tshark \
    curl wget jq dnsutils dnsmasq iperf3 netcat-openbsd \
    python3 python3-pip python3-prometheus-client \
    nftables iptables procps ethtool frr frr-pythontools tini \
    && rm -rf /var/lib/apt/lists/*
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["sleep", "infinity"]
