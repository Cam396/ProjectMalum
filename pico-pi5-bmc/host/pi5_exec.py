import socket, sys
cmd = sys.argv[1] if len(sys.argv) > 1 else "uname -a"
s = socket.create_connection(("192.168.77.2", 2324), timeout=15)
s.settimeout(20)
marker = "__PI5_QUERY_DONE__"
s.sendall(f"{cmd}\necho {marker}\nexit\n".encode("utf-8"))
out = b""
while marker.encode() not in out:
    d = s.recv(65536)
    if not d:
        break
    out += d
s.close()
text = out.decode("utf-8", errors="replace")
print(text.split(marker)[0], end="")
