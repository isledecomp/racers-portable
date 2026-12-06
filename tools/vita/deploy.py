#!/usr/bin/env python3
"""Push builds to a PS Vita running VitaShell's FTP server and fetch logs back.

VitaShell: press Select to start FTP; it shows the address (port 1337).

  deploy.py --host 192.168.1.50 install            upload build-vita/LEGORacers.vpk to ux0:/ (install it in VitaShell once)
  deploy.py --host 192.168.1.50 eboot              overwrite ux0:app/LEGORACER/eboot.bin with the current build
  deploy.py --host 192.168.1.50 data <dir>         upload LEGO.JAM, *.TUN and *.AVI from <dir> to ux0:data/racers/
  deploy.py --host 192.168.1.50 log                fetch ux0:data/racers/racers.log (printed and saved next to the build)
  deploy.py --host 192.168.1.50 get <remote> [local]
  deploy.py --host 192.168.1.50 put <local> <remote>
  deploy.py --host 192.168.1.50 ls <remote dir>
"""

import argparse
import ftplib
import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
VPK = os.path.join(ROOT, "build-vita", "LEGORacers.vpk")
TITLE_ID = "LEGORACER"
DATA_DIR = "ux0:/data/racers"


def connect(host, port):
    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=30)
    ftp.login()
    ftp.set_pasv(True)
    return ftp


def ensure_dir(ftp, path):
    # VitaShell accepts MKD on existing directories with an error we can ignore.
    try:
        ftp.mkd(path)
    except ftplib.error_perm:
        pass


def put(ftp, local, remote):
    size = os.path.getsize(local)
    print(f"put {local} -> {remote} ({size // 1024} KiB)")
    with open(local, "rb") as f:
        ftp.storbinary(f"STOR {remote}", f, blocksize=64 * 1024)


def get(ftp, remote, local):
    print(f"get {remote} -> {local}")
    with open(local, "wb") as f:
        ftp.retrbinary(f"RETR {remote}", f.write, blocksize=64 * 1024)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", required=True, help="Vita address, host or host:port (default port 1337)")
    parser.add_argument("command", choices=["install", "eboot", "data", "log", "get", "put", "ls"])
    parser.add_argument("args", nargs="*")
    options = parser.parse_args()

    host, _, port = options.host.partition(":")
    ftp = connect(host, int(port or 1337))

    if options.command == "install":
        put(ftp, VPK, "ux0:/LEGORacers.vpk")
        print("Now install ux0:/LEGORacers.vpk from VitaShell (X on the file).")
    elif options.command == "eboot":
        with zipfile.ZipFile(VPK) as vpk:
            eboot = vpk.read("eboot.bin")
        local = os.path.join(ROOT, "build-vita", "eboot.bin")
        with open(local, "wb") as f:
            f.write(eboot)
        put(ftp, local, f"ux0:/app/{TITLE_ID}/eboot.bin")
    elif options.command == "data":
        if not options.args:
            sys.exit("data: a directory with LEGO.JAM is required")
        source = options.args[0]
        ensure_dir(ftp, DATA_DIR)
        for name in sorted(os.listdir(source)):
            lower = name.lower()
            if lower == "lego.jam" or lower.endswith((".tun", ".avi")):
                put(ftp, os.path.join(source, name), f"{DATA_DIR}/{name}")
    elif options.command == "log":
        local = os.path.join(ROOT, "build-vita", "racers.log")
        get(ftp, f"{DATA_DIR}/racers.log", local)
        with open(local, "r", errors="replace") as f:
            print(f.read())
    elif options.command == "get":
        remote = options.args[0]
        local = options.args[1] if len(options.args) > 1 else os.path.basename(remote)
        get(ftp, remote, local)
    elif options.command == "put":
        put(ftp, options.args[0], options.args[1])
    elif options.command == "ls":
        ftp.cwd(options.args[0] if options.args else "ux0:/")
        ftp.retrlines("LIST")

    ftp.quit()


if __name__ == "__main__":
    main()
