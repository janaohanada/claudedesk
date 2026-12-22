#!/usr/bin/env python3
"""
Publica uma nova versao do firmware do ClaudeDesk no GitHub (OTA).

  1. Muda FW_VERSION em src/main.cpp (ex: "2.3.0").
  2. python tools/release.py [--repo utilizador/repositorio] [--notes "o que mudou"]

O script compila (pio run -e minitv), cria version.txt e publica a release v<versao>
com firmware.bin + version.txt (OTA) e claudedesk-full.bin (primeira instalacao)
usando o GitHub CLI (gh). Os ClaudeDesk com esse
repositorio configurado instalam-na sozinhos (verificam 2x por dia) ou no botao
"Procurar e instalar agora" da pagina web.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", help="utilizador/repositorio (por omissao: o repositorio git atual)")
    ap.add_argument("--notes", default="", help="notas da release")
    ap.add_argument("--no-build", action="store_true", help="usar o firmware.bin ja compilado")
    args = ap.parse_args()

    src = open(os.path.join(ROOT, "src", "main.cpp"), encoding="utf-8").read()
    m = re.search(r'FW_VERSION = "(\d+\.\d+\.\d+)"', src)
    if not m:
        sys.exit("FW_VERSION nao encontrado em src/main.cpp")
    ver = m.group(1)

    pio = shutil.which("pio") or os.path.expanduser(os.path.join("~", ".platformio", "penv",
                                                                 "Scripts" if os.name == "nt" else "bin", "pio"))
    if not args.no_build:
        subprocess.run([pio, "run", "-e", "minitv"], cwd=ROOT, check=True)
    build = os.path.join(ROOT, ".pio", "build", "minitv")
    fw = os.path.join(build, "firmware.bin")
    vt = os.path.join(build, "version.txt")
    with open(vt, "w") as f:
        f.write(ver + "\n")

    # full image (bootloader + partitions + firmware) for a first install at address 0x0
    pkgs = os.path.expanduser(os.path.join("~", ".platformio", "packages"))
    full = os.path.join(build, "claudedesk-full.bin")
    py = os.path.join(os.path.dirname(pio), "python.exe" if os.name == "nt" else "python")
    subprocess.run([py if os.path.exists(py) else sys.executable,
                    os.path.join(pkgs, "tool-esptoolpy", "esptool.py"), "--chip", "esp32", "merge_bin",
                    "-o", full, "--flash_mode", "dio", "--flash_freq", "40m", "--flash_size", "4MB",
                    "0x1000", os.path.join(build, "bootloader.bin"),
                    "0x8000", os.path.join(build, "partitions.bin"),
                    "0xe000", os.path.join(pkgs, "framework-arduinoespressif32", "tools", "partitions", "boot_app0.bin"),
                    "0x10000", fw], check=True)

    cmd = ["gh", "release", "create", "v" + ver, fw, vt, full, "--title", "ClaudeDesk " + ver,
           "--notes", args.notes or ("Firmware ClaudeDesk " + ver)]
    if args.repo:
        cmd += ["-R", args.repo]
    print("A publicar:", " ".join(cmd))
    subprocess.run(cmd, cwd=ROOT, check=True)
    print(f"Pronto: v{ver} publicada. Os ClaudeDesk atualizam-se sozinhos nas proximas 12 h.")


if __name__ == "__main__":
    main()
