#!/usr/bin/env python3
"""Simple FTP client for copying files to/from a running DaveOS instance.

Usage:
  daveftp.py [--host 127.0.0.1] [--port 2121] put <local> <remote> [--chmod 755]
  daveftp.py [--host 127.0.0.1] [--port 2121] get <remote> <local>
  daveftp.py [--host 127.0.0.1] [--port 2121] ls [remote_dir]
  daveftp.py [--host 127.0.0.1] [--port 2121] rm <remote>
  daveftp.py [--host 127.0.0.1] [--port 2121] mkdir <remote>
  daveftp.py [--host 127.0.0.1] [--port 2121] chmod <octal> <remote>

Examples:
  tools/daveftp.py put ~/linuxbin/hello_static /bin/hello_linux --chmod 755
  tools/daveftp.py ls /bin
  tools/daveftp.py get /etc/passwd /tmp/passwd
"""
import argparse
import ftplib
import os
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description="FTP client for DaveOS")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=2121)
    ap.add_argument("--timeout", type=float, default=15.0)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_put = sub.add_parser("put", help="Upload a local file to DaveOS")
    p_put.add_argument("local")
    p_put.add_argument("remote")
    p_put.add_argument("--chmod", dest="mode", default=None,
                       help="Optional octal mode, e.g. 755")

    p_get = sub.add_parser("get", help="Download a file from DaveOS")
    p_get.add_argument("remote")
    p_get.add_argument("local")

    p_ls = sub.add_parser("ls", help="List a directory on DaveOS")
    p_ls.add_argument("remote", nargs="?", default="/")

    p_rm = sub.add_parser("rm", help="Delete a file on DaveOS")
    p_rm.add_argument("remote")

    p_mkd = sub.add_parser("mkdir", help="Create a directory on DaveOS")
    p_mkd.add_argument("remote")

    p_chmod = sub.add_parser("chmod", help="Change file mode on DaveOS")
    p_chmod.add_argument("mode")
    p_chmod.add_argument("remote")

    args = ap.parse_args()

    ftp = ftplib.FTP()
    ftp.connect(args.host, args.port, timeout=args.timeout)
    ftp.login("anonymous", "")
    ftp.set_pasv(True)

    try:
        if args.cmd == "put":
            size = os.path.getsize(args.local)
            with open(args.local, "rb") as f:
                ftp.storbinary(f"STOR {args.remote}", f)
            print(f"uploaded {args.local} -> {args.remote} ({size} bytes)")
            if args.mode is not None:
                resp = ftp.sendcmd(f"SITE CHMOD {args.mode} {args.remote}")
                print(resp)
        elif args.cmd == "get":
            with open(args.local, "wb") as f:
                ftp.retrbinary(f"RETR {args.remote}", f.write)
            size = os.path.getsize(args.local)
            print(f"downloaded {args.remote} -> {args.local} ({size} bytes)")
        elif args.cmd == "ls":
            ftp.retrlines(f"LIST {args.remote}")
        elif args.cmd == "rm":
            print(ftp.delete(args.remote))
        elif args.cmd == "mkdir":
            print(ftp.mkd(args.remote))
        elif args.cmd == "chmod":
            print(ftp.sendcmd(f"SITE CHMOD {args.mode} {args.remote}"))
    finally:
        try:
            ftp.quit()
        except Exception:
            ftp.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
