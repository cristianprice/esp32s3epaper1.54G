#!/usr/bin/env python3
"""Stalled RETR with a 4 KB receive buffer set before connect. usage: m1_ftp_stall.py <ip> [path]"""
import ftplib, socket, sys, time
ip = sys.argv[1]
path = sys.argv[2] if len(sys.argv) > 2 else "/m1big.bin"
ftp = ftplib.FTP(ip, timeout=120); ftp.login(); ftp.voidcmd("TYPE I")
# Open the PASV data connection here so SO_RCVBUF is set before connect (the window is
# negotiated at connect time); the data socket is then never read.
host, port = ftp.makepasv()
ds = socket.socket(); ds.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096); ds.connect((host, port))
t1 = time.time()
ftp.putcmd("RETR " + path); print("prelim", ftp.getresp())
try:
    resp = ftp.voidresp()
except ftplib.Error as e:
    resp = str(e)
print(f"FTP stalled RETR (small rcvbuf from connect): {resp!r} after {time.time()-t1:.1f} s")
ds.close()
