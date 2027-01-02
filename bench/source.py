#!/usr/bin/env python3
# HTTP/1.0 server with a big body, for bench/bulk.sh and the lab:
#   source.py <port> <MiB> [address, 127.0.0.1]
import socket
import sys

port, mib = int(sys.argv[1]), int(sys.argv[2])
chunk = bytes(1 << 20)
head = f"HTTP/1.0 200 OK\r\nContent-Length: {mib << 20}\r\nConnection: close\r\n\r\n"
srv = socket.create_server((sys.argv[3] if len(sys.argv) > 3 else "127.0.0.1", port))
while True:
    conn, _ = srv.accept()
    with conn:
        try:
            if not conn.recv(4096):     # health check: connect and close
                continue
            conn.sendall(head.encode())
            for _ in range(mib):
                conn.sendall(chunk)
        except OSError:
            pass
