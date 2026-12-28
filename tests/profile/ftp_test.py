"""Loopback integration checks for the actual menu FTP server."""
import ftplib
import io
import socket
import subprocess
import sys
import tempfile
from pathlib import Path


def reject(func, expected="550"):
    try:
        func()
    except ftplib.all_errors as error:
        assert str(error).startswith(expected), error
    else:
        raise AssertionError("unexpected success")


def check(root, proc):
    def step(action=""):
        if action:
            proc.stdin.write(action.encode())
            proc.stdin.flush()
        response = proc.stdout.readline().decode().strip()
        assert response, "server stopped"
        port, connected, status = response.split(" ", 2)
        return int(port), int(connected), status

    def connect(login=True):
        f = ftplib.FTP(timeout=4)
        f.connect("127.0.0.1", port)
        if login:
            f.login("xbox", "xbox")
        return f

    def store(path, data=b"fixture"):
        return client.storbinary("STOR " + path, io.BytesIO(data))

    def get(path, offset=None):
        data = io.BytesIO()
        client.retrbinary("RETR " + path, data.write, rest=offset)
        return data.getvalue()

    drives = "CDEFGTUXYZ"
    for drive in drives:
        (root / drive).mkdir()
    (root / "E/PS1Prof").mkdir()
    (root / "E/PS1Prof/example.csv").write_bytes(b"frame,us\r\n1,16700\r\n")
    (root / "F/PS1Emu/roms").mkdir(parents=True)
    (root / "E/UDATA").mkdir()
    (root / "E/TDATA").mkdir()
    (root / "C/info.txt").write_bytes(b"readable")
    port, active, state = step()
    assert port and active == 0 and "Not connected" in state
    with connect(False) as bad:
        reject(lambda: bad.sendcmd("PWD"), "530")
        reject(lambda: bad.login("anonymous", "xbox"), "530")
        reject(lambda: bad.login("xbox", "78423012"), "530")
        assert not step("s")[1]
    with connect() as client:
        assert step("s")[1:] == (1, "FTP   127.0.0.1   Connected")
        assert client.pwd() == "/"
        assert set(client.nlst()) == set(drives)
        assert all(facts["type"] == "dir" for _, facts in client.mlsd())
        assert "type=dir;" in client.sendcmd("MLST /E")
        assert "type=dir;" in client.sendcmd("MLST /")
        # Use the actual name parsed by the client, never a hard-coded CWD.
        for _ in range(3):
            client.cwd("/F/PS1Emu")
            assert list(dict(client.mlsd())) == ["roms"]
            client.cwd("/e")
            rows = []
            client.retrlines("LIST", rows.append)
            listing = {row.split(maxsplit=8)[8]: row for row in rows}
            dirs = {"PS1Prof", "UDATA", "TDATA"}
            assert set(listing) == dirs
            assert all(row.startswith("d") and "Opening data" not in row for row in rows)
            client.cwd(next(name for name in listing if name.startswith("PS1")))
            assert get("example.csv") == (root / "E/PS1Prof/example.csv").read_bytes()
            client.cwd("..")
            items = dict(client.mlsd())
            assert set(items) == dirs == set(client.nlst())
            for name, facts in items.items():
                assert facts["type"] == "dir" and facts["size"] == "0"
                assert facts["modify"].isdigit() and len(facts["modify"]) == 14
                client.cwd(name)
                assert client.pwd() == "/E/" + name
                client.cwd("..")
            client.cwd(next(name for name in items if name.startswith("PS1")))
        assert client.pwd() == "/E/PS1Prof"
        assert get("example.csv") == (root / "E/PS1Prof/example.csv").read_bytes()
        assert get("/C/info.txt") == b"readable"
        assert client.size("example.csv") == 19
        assert client.sendcmd("MDTM example.csv").startswith("213 ")
        assert "type=file;" in client.sendcmd("MLST example.csv")
        client.cwd("..")
        assert client.pwd() == "/E"
        client.cwd("../../..")
        assert client.pwd() == "/"
        assert client.mkd("/F/Test Games") == "/F/Test Games"
        client.mkd("/G/covers")
        store("/G/covers/Example [TEST-00001].png")
        store("/D/Test.cue")
        store("/E/Box.JPG")
        client.cwd("/F/Test Games")
        payload = bytes(range(256)) * 1027
        store("Sample 1.bin", payload)
        assert get("Sample 1.bin") == payload
        assert get("Sample 1.bin", 125045) == payload[125045:]
        assert client.size("Sample 1.bin") == len(payload)
        assert client.nlst() == ["Sample 1.bin"]
        # Every mounted volume uses identical filesystem operations, regardless
        # of the filename extension. These are all temporary test directories.
        for drive in drives:
            folder = "/" + drive + "/Test Folder"
            assert client.mkd(folder) == folder
            dest = folder + "/test.dat"
            store(dest, b"first")
            assert get(dest) == b"first"
            store(dest, b"next")
            assert get(dest) == b"next"
            client.rename(dest, folder + "/renamed.cfg")
            assert client.nlst(folder) == ["renamed.cfg"]
            reject(lambda: client.rmd(folder))
            client.delete(folder + "/renamed.cfg")
            client.rmd(folder)
        for path in ("/H/no.bin", "E:\\no.bin", "bad/name.bin", "bad?.png",
                     "a" * 260 + ".jpg", "name. /hidden.bin", "/E", "/", "../.."):
            reject(lambda: store(path))
        reject(lambda: client.rmd("/C"))
        reject(lambda: client.delete("/E"))
        reject(lambda: client.sendcmd("RNFR /F"))
        reject(lambda: client.sendcmd("RNTO newname"), "503")
        with client.transfercmd("STOR Sample 1.bin") as data:
            data.sendall(b"partial replacement")
            assert client.sendcmd("ABOR").startswith("226")
        assert get("Sample 1.bin") == payload
        assert not list(root.rglob("*.tmp"))
        reject(lambda: client.sendcmd("REST 2147483648"), "501")
        reject(lambda: get("Sample 1.bin", len(payload)+1), "551")
        assert client.sendcmd("NOOP").startswith("200")
        # A multi-packet directory listing, also via extended passive mode.
        for i in range(100):
            (root / "F/Test Games" / ("%03d.chd" % i)).touch()
        entries = dict(client.mlsd())
        assert len(entries) == 101 and int(entries["Sample 1.bin"]["size"]) == len(payload)
        host, data_port = ftplib.parse229(client.sendcmd("EPSV"), client.sock.getpeername())
        with socket.create_connection((host, data_port), 4) as data:
            assert client.sendcmd("LIST -la").startswith("150")
            lines = data.makefile("rb").read().splitlines()
            assert len(lines) == 101 and any(b"Sample 1.bin" in row for row in lines)
        assert client.voidresp().startswith("226")
        with client.transfercmd("STOR pending.chd") as data:
            data.sendall(payload[:5000])
            assert "Transferring" in step("s")[2]
            with connect() as browser, connect() as other:
                assert len(browser.nlst("/F/Test Games")) == 101
                assert other.nlst("/E/PS1Prof") == ["example.csv"]
                reject(lambda: other.storbinary("STOR /F/Test Games/pending.chd", io.BytesIO(b"x")))
                assert not (root / "F/Test Games/pending.chd").exists()
                assert len(list(root.rglob("*.tmp"))) == 1
                for _ in range(3):
                    assert browser.sendcmd("NOOP").startswith("200")
            assert client.sendcmd("ABOR").startswith("226")
        assert not list(root.rglob("*.tmp")) and not list(root.rglob("pending.chd"))
    assert not step("s")[1]
    for stop, resume in [("o", "i"), ("d", "u")]:
        client = connect()
        with client.transfercmd("STOR /G/shutdown.iso") as data:
            data.sendall(b"partial")
            assert list(root.rglob("*.tmp"))
            result = step(stop)
            assert result[0] == result[1] == 0
            assert ("Off" if stop == "o" else "Waiting") in result[2]
            assert not list(root.rglob("*.tmp")) and not (root / "G/shutdown.iso").exists()
        client.close()
        port, active, _ = step(resume)
        assert port and not active
        with connect() as client:
            assert get("/F/Test Games/Sample 1.bin") == payload
    print("FTP loopback passed: login, drives, listings, transfers, 3 clients, "
          "Xbox formatting, E/PS1Prof, replace, rename, delete, abort, disable, network recovery")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        with subprocess.Popen([str(Path(sys.argv[1]).resolve())], cwd=work,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as server:
            try:
                check(Path(work), server)
            finally:
                if server.poll() is None:
                    server.stdin.write(b"q")
                    server.stdin.flush()
                    server.wait(timeout=5)
            assert server.returncode == 0
