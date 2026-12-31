# load generators for bench/ and lab/, nothing from the project
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends wrk apache2-utils curl iproute2 procps \
    && rm -rf /var/lib/apt/lists/*
COPY report.lua /usr/local/share/report.lua
CMD ["sleep", "infinity"]
