#!/usr/bin/env python3
"""Grava build/DispTemp.bin na partição app0 (ota_0) do DispTemp (ESP32-C3)."""
import os
import subprocess
import sys

BUILD_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'build')
BIN_FILE = os.path.join(BUILD_DIR, 'DispTemp.bin')
APP0_OFFSET = '0x20000'   # partitions.csv: app0,app,ota_0,0x00020000
PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM3'
BAUD = '921600'

if not os.path.exists(BIN_FILE):
    print(f"Erro: {BIN_FILE} não encontrado. Rode 'idf.py build' antes.")
    sys.exit(1)

print(f"Gravando {BIN_FILE} na partição app0 ({APP0_OFFSET}) pela porta {PORT}...")
cmd = [sys.executable, '-m', 'esptool', '--chip', 'esp32c3', '--port', PORT, '--baud', BAUD,
       'write_flash', APP0_OFFSET, BIN_FILE]
sys.exit(subprocess.run(cmd).returncode)
