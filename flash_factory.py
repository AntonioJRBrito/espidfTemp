#!/usr/bin/env python3
"""Grava build/DispTemp_factory.bin na partição factory do DispTemp (ESP32-C3)."""
import os
import subprocess
import sys

BUILD_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'build')
BIN_FILE = os.path.join(BUILD_DIR, 'DispTemp_factory.bin')
FACTORY_OFFSET = '0x2A0000'   # partitions.csv: factory,app,factory,0x002A0000
PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM3'
BAUD = '921600'

if not os.path.exists(BIN_FILE):
    print(f"Erro: {BIN_FILE} não encontrado.")
    print("Copie build/DispTemp.bin para build/DispTemp_factory.bin antes de executar.")
    sys.exit(1)

print(f"Gravando {BIN_FILE} na partição factory ({FACTORY_OFFSET}) pela porta {PORT}...")
cmd = [sys.executable, '-m', 'esptool', '--chip', 'esp32c3', '--port', PORT, '--baud', BAUD,
       'write_flash', FACTORY_OFFSET, BIN_FILE]
sys.exit(subprocess.run(cmd).returncode)
