#!/usr/bin/env python3
"""FTP helper for the dataset tests (the device's FTP server takes any user and password).
  ftp_put.py <device> put <local file> [<remote name>]   -> STOR /snmp/<remote name>
  ftp_put.py <device> del <remote name>                   -> DELE /snmp/<remote name>
  ftp_put.py <device> ren <from name> <to name>           -> RNFR/RNTO inside /snmp
  ftp_put.py <device> get <remote name> <local file>      -> RETR /snmp/<remote name>"""
import ftplib
import os
import sys

dev, op = sys.argv[1], sys.argv[2]
ftp = ftplib.FTP(dev, timeout=60)
ftp.login("test", "test")
ftp.cwd("/snmp")
if op == "put":
    src = sys.argv[3]
    dst = sys.argv[4] if len(sys.argv) > 4 else os.path.basename(src)
    with open(src, "rb") as f:
        print(ftp.storbinary("STOR " + dst, f, blocksize=32768))
elif op == "del":
    try:
        print(ftp.delete(sys.argv[3]))
    except ftplib.error_perm as e:
        print("not deleted:", e)
elif op == "ren":
    print(ftp.rename(sys.argv[3], sys.argv[4]))
elif op == "get":
    with open(sys.argv[4], "wb") as f:
        print(ftp.retrbinary("RETR " + sys.argv[3], f.write))
ftp.quit()
