#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the CH32V30x USBHS fast vector up to mret with a destructive ISR callback.

From the repo root, after tools/get_deps.py ch32v30x, with riscv-none-elf-gcc,
unicorn (2.1.4) and pyelftools installed, run python test/unit-test/test_wch_usbhs_fp.py.
The emulator supplies memory for USBHS registers and starts after hardware interrupt entry.
"""

from pathlib import Path
import subprocess
import tempfile
import unittest

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_RISCV, UC_MODE_RISCV32
from unicorn.riscv_const import (UC_RISCV_REG_F0, UC_RISCV_REG_FCSR, UC_RISCV_REG_MSTATUS,
                                 UC_RISCV_REG_PC, UC_RISCV_REG_RA, UC_RISCV_REG_SP)

SDK = 'hw/mcu/wch/ch32v307/EVT/EXAM/SRC'
SP = 0x80000
MRET = bytes.fromhex('73002030')


def build(directory, abi, disable):
    # Prime one IN transfer so both it and SOF reach dcd_event_handler through different C helpers.
    fixture = directory / 'fixture.c'
    fixture.write_text('''
#include "portable/wch/usbhs_v1/dcd_wch_usbhs_v1.c"
void prepare(void) {
  xfer_status[1][TUSB_DIR_IN].valid = true;
  xfer_status[1][TUSB_DIR_IN].is_iso = true;
}
''')
    callback = directory / 'callback.S'
    volatile = [i for i in range(32) if abi == 'ilp32' or i not in (8, 9, *range(18, 28))]
    callback.write_text('.text\n.global dcd_event_handler\ndcd_event_handler:\n  li t0,0x66\n  fscsr t0\n'
                        + ''.join(f'  fmv.w.x f{i},zero\n' for i in volatile) + '  ret\n')
    elf = directory / 'test.elf'
    options = ['-DCFG_TUD_WCH_USBHS_SAVE_FP=0'] if disable else []
    subprocess.run(['riscv-none-elf-gcc', '-Os', '-march=rv32imafc_zicsr_zifencei', f'-mabi={abi}',
                    '-nostartfiles', '-msmall-data-limit=0', '-Wl,--no-relax,-Ttext=0x10000,-e,prepare',
                    '-DCFG_TUSB_MCU=OPT_MCU_CH32V307', '-Isrc', '-Iexamples/device/uac2_speaker_fb/src',
                    '-Ihw/bsp/ch32v30x', f'-I{SDK}/Peripheral/inc', f'-I{SDK}/Core',
                    *options, fixture, callback, '-o', elf], check=True)
    return elf


class TestUsbhsFp(unittest.TestCase):
    def exercise(self, elf, token, disable):
        cpu = Uc(UC_ARCH_RISCV, UC_MODE_RISCV32)
        cpu.mem_map(0x1000, SP - 0x1000)
        cpu.mem_map(0x40023000, 0x1000)
        with elf.open('rb') as stream:
            image = ELFFile(stream)
            for segment in image.iter_segments():
                if segment['p_type'] == 'PT_LOAD' and segment['p_filesz']:
                    cpu.mem_write(segment['p_vaddr'], segment.data())
            symbols = image.get_section_by_name('.symtab')
            vector = symbols.get_symbol_by_name('dcd_int_handler_fast')[0]
            callback = symbols.get_symbol_by_name('dcd_event_handler')[0]['st_value']
            end = vector['st_value'] + vector['st_size'] - len(MRET)
            start = image['e_entry']

        self.assertEqual(cpu.mem_read(end, len(MRET)), MRET)
        cpu.mem_write(0x4002340a, bytes([2, token]))  # INT_FG = TRANSFER, INT_ST = token + endpoint
        cpu.reg_write(UC_RISCV_REG_MSTATUS, 0x6000)
        cpu.reg_write(UC_RISCV_REG_SP, SP)
        cpu.reg_write(UC_RISCV_REG_RA, vector['st_value'])
        cpu.emu_start(start, vector['st_value'], count=1000)
        self.assertEqual(cpu.reg_read(UC_RISCV_REG_PC), vector['st_value'])
        cpu.reg_write(UC_RISCV_REG_RA, 0)
        cpu.reg_write(UC_RISCV_REG_FCSR, 0x23)
        values = [0x3f800000 + i for i in range(32)]
        for i, value in enumerate(values):
            cpu.reg_write(UC_RISCV_REG_F0 + i, value)
        cpu.emu_start(vector['st_value'], callback, count=1000)
        self.assertEqual(cpu.reg_read(UC_RISCV_REG_PC), callback)
        self.assertEqual(cpu.reg_read(UC_RISCV_REG_SP) % 16, 0)
        cpu.emu_start(callback, end, count=1000)
        self.assertEqual(cpu.reg_read(UC_RISCV_REG_PC), end)
        self.assertEqual(cpu.reg_read(UC_RISCV_REG_SP), SP)
        actual = [cpu.reg_read(UC_RISCV_REG_F0 + i) & 0xffffffff for i in range(32)]
        if disable:  # Negative control: the callback must actually have run.
            self.assertEqual(actual[14], 0)
            self.assertEqual(cpu.reg_read(UC_RISCV_REG_FCSR), 0x66)
        else:
            self.assertEqual(actual, values)
            self.assertEqual(cpu.reg_read(UC_RISCV_REG_FCSR), 0x23)

    def test_fast_vector(self):
        with tempfile.TemporaryDirectory() as tmp:
            for abi, disable in [('ilp32f', False), ('ilp32', False), ('ilp32f', True)]:
                elf = build(Path(tmp), abi, disable)
                for token in (0x10, 0x21):  # SOF, EP1 IN
                    with self.subTest(abi=abi, disable=disable, token=token):
                        self.exercise(elf, token, disable)


if __name__ == '__main__':
    unittest.main()
