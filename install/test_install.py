"""install.bat and uninstall.bat on made-up game folders: python install/test_install.py"""
import ctypes
import os
import shutil
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FILES = ["d3d11.dll", "dxgi.dll", "dxvk.conf", "nvngx_dlss.dll"]


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


def read(path):
    with open(path) as f:
        return f.read()


class InUse:
    """Holds a file open like the running game: it can be read, not replaced or deleted."""
    def __init__(self, path):
        self.k = ctypes.WinDLL("kernel32")
        self.k.CreateFileW.restype = ctypes.c_void_p
        self.handle = self.k.CreateFileW(path, 0x80000000, 1, None, 3, 0, None)
        assert self.handle != ctypes.c_void_p(-1).value

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.k.CloseHandle(ctypes.c_void_p(self.handle))


def main(tmp):
    src = os.path.join(tmp, "mod")
    os.makedirs(src)
    for f in FILES:
        write(os.path.join(src, f), "mod")
    for f in ("install.bat", "uninstall.bat"):
        with open(os.path.join(HERE, f), newline="") as i, open(os.path.join(src, f), "w", newline="\r\n") as o:
            o.write(i.read().replace("\r\n", "\n"))

    def run(bat, game, pasted=""):
        return subprocess.run(["cmd", "/c", os.path.join(src, bat), game], input=pasted, capture_output=True, text=True).returncode

    def new_game(name):
        game = os.path.join(tmp, name)
        os.makedirs(game)
        write(os.path.join(game, "NieRAutomata.exe"), "")
        write(os.path.join(game, "d3d11.dll"), "other mod")
        return game, os.path.join(game, "d3d11.dll"), os.path.join(game, "nier_remastered_backup")

    # The default Steam path has parentheses; installing twice keeps the first backup
    game, dll, backup = new_game(r"Program Files (x86)\Game")
    assert run("install.bat", game) == 0 and run("install.bat", game) == 0
    assert all(read(os.path.join(game, f)) == "mod" for f in FILES)

    # The game is running: nothing is lost, and it works once the game is closed
    with InUse(dll):
        assert run("uninstall.bat", game) != 0
    assert read(os.path.join(backup, "d3d11.dll")) == "other mod"
    assert run("uninstall.bat", game) == 0
    assert sorted(os.listdir(game)) == ["NieRAutomata.exe", "d3d11.dll"] and read(dll) == "other mod"

    # Again: the other mod's file is not ours to delete
    assert run("uninstall.bat", game) != 0 and read(dll) == "other mod"

    # Install while the game is running says so, and a later install still has the backup
    game, dll, backup = new_game("Game 2")
    with InUse(dll):
        assert run("install.bat", game) != 0
    assert run("install.bat", game) == 0 and read(dll) == "mod"
    assert read(os.path.join(backup, "d3d11.dll")) == "other mod"

    # No game in that folder: asks for it, and takes the path with or without quotes
    for pasted in (game, f'"{game}"'):
        assert run("uninstall.bat", tmp, pasted + "\n") == 0 and read(dll) == "other mod"
        assert run("install.bat", tmp, pasted + "\n") == 0 and read(dll) == "mod"

    # No game there, and a zip that was not fully extracted
    assert run("install.bat", tmp) != 0
    os.remove(os.path.join(src, "dxgi.dll"))
    assert run("install.bat", new_game("Game 3")[0]) != 0
    print("test_install: all checks passed")


if __name__ == "__main__":
    folder = tempfile.mkdtemp()
    try:
        main(folder)
    finally:
        shutil.rmtree(folder, ignore_errors=True)
