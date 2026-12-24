#!/usr/bin/env python3
"""Run the synthetic TI8168 machine against generated sparse NAND fixtures."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

from probe_runtime import (
    machine_help_line,
    probe_dmm_bootstrap,
    probe_sram,
    probe_wfi_barrier,
    verify_base_registers,
)
from probe_support import qtest_command, qtest_only, recv_line

GPMC = 0x50000000
GPMC_NAND_COMMAND = GPMC + 0x7C
GPMC_NAND_ADDRESS = GPMC + 0x80
GPMC_NAND_DATA = GPMC + 0x84
NAND_PAGE_SIZE = 0x800
NAND_OOB_SIZE = 0x40
NAND_PAGES_PER_BLOCK = 0x40
BANK0_OFFSET = 0
BANK0_SIZE = 0x10000000
BANK0_OOB_SIZE = 0x00800000
BACKING_MAIN = bytes((0xF3, 0xA5))
BACKING_OOB = bytes((0xB7,))
REPOSITORY_ROOT = Path(__file__).resolve().parents[3]
FIXTURE_PARENT = REPOSITORY_ROOT / ".work" / "build"


def create_sparse_fixture(path: Path, size: int, values: tuple[tuple[int, bytes], ...]) -> None:
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_CLOEXEC", 0)
    descriptor = os.open(path, flags, 0o600)
    try:
        os.ftruncate(descriptor, size)
        for offset, value in values:
            if os.pwrite(descriptor, value, offset) != len(value):
                raise RuntimeError(f"short fixture write: {path}")
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def command(qtest: object, value: int) -> None:
    qtest_command(qtest, f"writeb {GPMC_NAND_COMMAND:#x} {value:#x}")


def address(qtest: object, value: int) -> None:
    qtest_command(qtest, f"writeb {GPMC_NAND_ADDRESS:#x} {value & 0xFF:#x}")


def select_page(qtest: object, row: int, column: int = 0) -> None:
    command(qtest, 0x00)
    for value in (column, column >> 8, row, row >> 8, row >> 16):
        address(qtest, value)
    command(qtest, 0x30)


def expect_byte(qtest: object, row: int, column: int, expected: int) -> None:
    select_page(qtest, row, column)
    data_byte(qtest, expected)


def data_byte(qtest: object, expected: int) -> None:
    qtest_command(qtest, f"readb {GPMC_NAND_DATA:#x}", f"OK 0x{expected:016x}")


def status(qtest: object, expected: int = 0xC0) -> None:
    command(qtest, 0x70)
    data_byte(qtest, expected)


def load_byte(qtest: object, row: int, column: int, value: int) -> None:
    command(qtest, 0x80)
    for address_byte in (column, column >> 8, row, row >> 8, row >> 16):
        address(qtest, address_byte)
    qtest_command(qtest, f"writeb {GPMC_NAND_DATA:#x} {value:#x}")


def program_byte(qtest: object, row: int, column: int, value: int,
                 expected_status: int = 0xC0) -> None:
    load_byte(qtest, row, column, value)
    command(qtest, 0x10)
    status(qtest, expected_status)


def erase_block(qtest: object, row: int, expected_status: int = 0xC0) -> None:
    command(qtest, 0x60)
    for address_byte in (row, row >> 8, row >> 16):
        address(qtest, address_byte)
    command(qtest, 0xD0)
    status(qtest, expected_status)


def status_before_any_command(qemu: Path, machine: str) -> None:
    with qtest_only(qemu, machine, "aula-nand-reset-") as qtest:
        status(qtest)


def stale_read_window(qemu: Path, machine: str) -> None:
    """A read window must not survive into the page that was written last."""
    low, high = 0, NAND_PAGES_PER_BLOCK
    for read_row, written_row in ((high, low), (low, high)):
        for write in (lambda q, row: program_byte(q, row, 0, 0), erase_block):
            with qtest_only(qemu, machine, "aula-nand-window-") as qtest:
                select_page(qtest, read_row)
                write(qtest, written_row)
                command(qtest, 0x00)
                data_byte(qtest, 0xFF)
    # Polling the status in the middle of a page read keeps the position.
    with qtest_only(qemu, machine, "aula-nand-window-") as qtest:
        expect_byte(qtest, low, 0, BACKING_MAIN[0])
        status(qtest)
        command(qtest, 0x00)
        data_byte(qtest, BACKING_MAIN[1])


def unconfirmed_sequences(qemu: Path, machine: str) -> None:
    row, other = 0, NAND_PAGES_PER_BLOCK
    with qtest_only(qemu, machine, "aula-nand-confirm-") as qtest:
        program_byte(qtest, row, 1, 0)
        expect_byte(qtest, other, 0, 0x5A)
        command(qtest, 0x10)  # Program confirm without its setup command.
        expect_byte(qtest, other, 0, 0x5A)
        expect_byte(qtest, row, 0, BACKING_MAIN[0])
        command(qtest, 0xD0)  # Erase confirm without its setup command.
        expect_byte(qtest, row, 0, BACKING_MAIN[0])
        load_byte(qtest, row, 0, 0x11)
        command(qtest, 0x85)  # Random data input is not modelled.
        command(qtest, 0x10)
        status(qtest, 0xC1)
        expect_byte(qtest, row, 0, BACKING_MAIN[0])


def parameter_page(qemu: Path, machine: str) -> None:
    with qtest_only(qemu, machine, "aula-nand-onfi-") as qtest:
        command(qtest, 0xEC)
        address(qtest, 0)
        page = []
        for _ in range(102):
            qtest.sendall(f"readb {GPMC_NAND_DATA:#x}\n".encode())
            page.append(int(recv_line(qtest).removeprefix("OK "), 16))
        if bytes(page[:4]) != b"ONFI":
            raise RuntimeError("parameter page signature is missing")
        # High nibble: column cycles; low nibble: row cycles.
        if page[101] != 0x23:
            raise RuntimeError(f"parameter page address cycles are {page[101]:#x}, expected 0x23")


def read_only_nand(qemu: Path, machine: str) -> None:
    with qtest_only(qemu, machine.replace("nand-cow=on", "nand-cow=off"),
                    "aula-nand-readonly-") as qtest:
        status(qtest, 0x40)
        program_byte(qtest, 0, 0, 0, expected_status=0x41)
        expect_byte(qtest, 0, 0, BACKING_MAIN[0])
        erase_block(qtest, 0, expected_status=0x41)
        expect_byte(qtest, 0, 0, BACKING_MAIN[0])


def machine_properties(main_path: Path, oob_path: Path) -> str:
    return (
        "ti8168-mediaboard,nand-profile=synthetic-read-only,nand-cow=on,"
        f"nand-mtd0-image={main_path},nand-mtd0-oob-image={oob_path}"
    )


def exercise_process(qemu: Path, machine: str, mutate: bool) -> None:
    row = BANK0_OFFSET // NAND_PAGE_SIZE
    adjacent_row = row + NAND_PAGES_PER_BLOCK
    with qtest_only(qemu, machine, "aula-synthetic-qtest-") as qtest:
        verify_base_registers(qtest)
        probe_sram(qtest)
        probe_wfi_barrier(qtest)
        probe_dmm_bootstrap(qtest)
        expect_byte(qtest, row, 0, BACKING_MAIN[0])
        expect_byte(qtest, row, 1, BACKING_MAIN[1])
        expect_byte(qtest, row, NAND_PAGE_SIZE, BACKING_OOB[0])
        expect_byte(qtest, adjacent_row, 0, 0x5A)
        expect_byte(qtest, adjacent_row, NAND_PAGE_SIZE, 0x6B)
        if mutate:
            program_byte(qtest, row, 0, 0x3F)
            expect_byte(qtest, row, 0, 0x33)
            expect_byte(qtest, row, 1, BACKING_MAIN[1])
            expect_byte(qtest, row, NAND_PAGE_SIZE, BACKING_OOB[0])
            erase_block(qtest, row)
            expect_byte(qtest, row, 0, 0xFF)
            expect_byte(qtest, row, NAND_PAGE_SIZE, 0xFF)
            expect_byte(qtest, adjacent_row, 0, 0x5A)
            expect_byte(qtest, adjacent_row, NAND_PAGE_SIZE, 0x6B)


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {Path(sys.argv[0]).name} QEMU_SYSTEM_ARM")
    qemu = Path(sys.argv[1]).resolve(strict=True)
    FIXTURE_PARENT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(
        prefix="aula-synthetic-nand-", dir=FIXTURE_PARENT
    ) as name:
        fixture_dir = Path(name)
        main_path = fixture_dir / "bank0.bin"
        oob_path = fixture_dir / "bank0.oob.bin"
        create_sparse_fixture(
            main_path,
            BANK0_SIZE,
            ((0, BACKING_MAIN), (NAND_PAGES_PER_BLOCK * NAND_PAGE_SIZE, b"\x5a")),
        )
        create_sparse_fixture(
            oob_path,
            BANK0_OOB_SIZE,
            ((0, BACKING_OOB), (NAND_PAGES_PER_BLOCK * NAND_OOB_SIZE, b"\x6b")),
        )
        machine = machine_properties(main_path, oob_path)
        status_before_any_command(qemu, machine)
        stale_read_window(qemu, machine)
        unconfirmed_sequences(qemu, machine)
        parameter_page(qemu, machine)
        read_only_nand(qemu, machine)
        exercise_process(qemu, machine, mutate=True)
        exercise_process(qemu, machine, mutate=False)
        adjacent_main_offset = NAND_PAGES_PER_BLOCK * NAND_PAGE_SIZE
        adjacent_oob_offset = NAND_PAGES_PER_BLOCK * NAND_OOB_SIZE
        main_descriptor = os.open(main_path, os.O_RDONLY)
        try:
            actual_main = os.pread(main_descriptor, len(BACKING_MAIN), 0)
            actual_adjacent_main = os.pread(main_descriptor, 1, adjacent_main_offset)
        finally:
            os.close(main_descriptor)
        if actual_main != BACKING_MAIN or actual_adjacent_main != b"\x5a":
            raise RuntimeError("QEMU modified the immutable synthetic main backing")
        oob_descriptor = os.open(oob_path, os.O_RDONLY)
        try:
            actual_oob = os.pread(oob_descriptor, len(BACKING_OOB), 0)
            actual_adjacent_oob = os.pread(oob_descriptor, 1, adjacent_oob_offset)
        finally:
            os.close(oob_descriptor)
        if actual_oob != BACKING_OOB or actual_adjacent_oob != b"\x6b":
            raise RuntimeError("QEMU modified the immutable synthetic OOB backing")
    print(machine_help_line(qemu))
    print("synthetic-only machine and NAND COW probes passed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1) from exc
