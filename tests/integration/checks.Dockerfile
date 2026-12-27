# C8: uneltele pentru checks.sh; acelasi gcc si acelasi valgrind pe orice laptop
FROM debian:stable-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc libc6-dev make valgrind curl procps wrk \
    && rm -rf /var/lib/apt/lists/*
