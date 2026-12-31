# build stage: compiler and headers, thrown away after
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev make \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile ./
COPY include include
COPY src src
COPY tools tools
COPY tests tests
RUN make -j"$(nproc)" lb lb_worker lbctl stub_worker build/tests/backends/backend

# runtime stage: only the binaries and glibc
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends curl procps iproute2 tcpdump \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/lb /src/lb_worker /src/lbctl /src/stub_worker /usr/local/bin/
COPY --from=build /src/build/tests/backends/backend /usr/local/bin/backend
COPY lab/lb.conf /etc/lb/lb.conf
EXPOSE 8080
CMD ["lb", "--worker-bin", "/usr/local/bin/lb_worker", "/etc/lb/lb.conf"]
