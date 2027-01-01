import json
from pathlib import Path
import struct
from types import SimpleNamespace

import pytest

from tools import check_firmware_budgets as budgets


DRAM = 0x3FC88000
IRAM = 0x40374000


def write_elf(path: Path, sections: list[tuple[str, int, int]]) -> None:
    """Write a small ELF32 image with real section headers for parser fixtures."""
    names = [name for name, _, _ in sections] + [".shstrtab"]
    name_offsets: dict[str, int] = {}
    strings = b"\0"
    for name in names:
        name_offsets[name] = len(strings)
        strings += name.encode() + b"\0"
    section_count = len(sections) + 2
    section_offset = 52
    string_offset = section_offset + section_count * 40
    ident = b"\x7fELF" + bytes([1, 1, 1, 0]) + bytes(8)
    header = ident + struct.pack(
        "<HHIIIIIHHHHHH",
        2, 94, 1, 0, 0, section_offset, 0, 52, 0, 0, 40, section_count, section_count - 1,
    )
    headers = [struct.pack("<IIIIIIIIII", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
    for name, address, size in sections:
        headers.append(
            struct.pack(
                "<IIIIIIIIII",
                name_offsets[name], 8 if name == ".dram0.bss" else 1, 0x2,
                address, 0, size, 0, 0, 1, 0,
            )
        )
    headers.append(
        struct.pack(
            "<IIIIIIIIII", name_offsets[".shstrtab"], 3, 0, 0,
            string_offset, len(strings), 0, 0, 1, 0,
        )
    )
    path.write_bytes(header + b"".join(headers) + strings)


def make_build(
    root: Path,
    firmware_size: int = 0x1000,
    include_bss: bool = True,
    include_elf_bss: bool = True,
    exclude_elf_optional: bool = False,
    empty_iram_data: bool = False,
    load_address: bool = False,
    bss_size: int = 0x30,
) -> dict[str, Path]:
    root.mkdir(parents=True, exist_ok=True)
    partitions = root / "partitions.csv"
    partitions.write_text(
        "# Name, Type, SubType, Offset, Size, Flags\n"
        "app0, app, ota_0, 0x10000, 0x1000,\n"
        "app1, app, ota_1, 0x11000, 0x1000,\n"
    )
    firmware = root / "firmware.bin"
    firmware.write_bytes(b"\0" * firmware_size)
    sections = [
        (".iram0.vectors", IRAM, 0x10),
        (".iram0.text", IRAM + 0x10, 0x20),
        (".iram0.data", IRAM + 0x30, 0 if empty_iram_data else 1),
        (".dram0.dummy", DRAM, 0x100),
        (".dram0.data", DRAM + 0x100, 0x20),
        (".noinit", DRAM + 0x120, 0),
    ]
    if include_bss:
        sections.append((".dram0.bss", DRAM + 0x120, bss_size))
    elf_sections = sections if include_elf_bss else [s for s in sections if s[0] != ".dram0.bss"]
    if exclude_elf_optional:
        elf_sections = [s for s in elf_sections if s[0] not in {".noinit", ".iram0.data"}]
    elf = root / "firmware.elf"
    write_elf(elf, elf_sections)
    map_path = root / "firmware.map"
    map_lines = [
        "Memory Configuration",
        "Name             Origin             Length             Attributes",
        f"iram0_0_seg      0x{IRAM:016x} 0x{0x1000:016x} xr",
        f"dram0_0_seg      0x{DRAM:016x} 0x{0x4000:016x} rw",
        "Linker script and memory map",
    ]
    map_lines.extend(
        f"{name} 0x{address:016x} 0x{size:x}"
        + (
            " load address 0x0000000000001000"
            if load_address and name == ".dram0.data"
            else ""
        )
        for name, address, size in sections
    )
    map_path.write_text("\n".join(map_lines) + "\n")
    return {"firmware": firmware, "elf": elf, "map": map_path, "partitions": partitions}


def measure(paths: dict[str, Path]) -> dict:
    return budgets.measure_build(
        paths["firmware"], paths["elf"], paths["map"], paths["partitions"]
    )


def test_exact_ota_fit_and_static_memory_are_reported(tmp_path):
    report = measure(make_build(tmp_path))

    assert report["binary_bytes"] == 0x1000
    assert report["app_capacity_bytes"] == 0x1000
    assert report["free_slot_bytes"] == 0
    assert report["static_internal_dram_bytes"] == 0x50
    assert report["reserved_internal_dram_bytes"] == 0x100
    assert report["static_allocated_internal_dram_bytes"] == 0x150
    assert report["static_internal_iram_bytes"] == 0x31
    assert "runtime heap peaks are not measured" in report["measurement"]


def test_capacity_uses_the_smaller_of_both_ota_slots(tmp_path):
    paths = make_build(tmp_path, firmware_size=0x800)
    paths["partitions"].write_text(
        "app0, app, ota_0, 0x10000, 0x1000,\n"
        "app1, app, ota_1, 0x11000, 0x800,\n"
    )

    report = measure(paths)

    assert report["app_capacity_bytes"] == 0x800
    assert report["free_slot_bytes"] == 0


def test_one_byte_over_smallest_ota_slot_fails(tmp_path):
    paths = make_build(tmp_path, firmware_size=0x1001)

    with pytest.raises(budgets.BudgetError, match="slot overflow"):
        measure(paths)


def test_missing_map_section_data_fails(tmp_path):
    paths = make_build(tmp_path, include_bss=False)

    with pytest.raises(budgets.BudgetError, match="missing section data.*dram0.bss"):
        measure(paths)


def test_missing_elf_section_data_fails(tmp_path):
    paths = make_build(tmp_path, include_elf_bss=False)

    with pytest.raises(budgets.BudgetError, match="missing ELF section data.*dram0.bss"):
        measure(paths)


def test_map_load_address_suffix_is_accepted(tmp_path):
    # GNU ld appends this suffix when a RAM section is loaded from flash.
    report = measure(make_build(tmp_path, load_address=True))

    assert report["binary_bytes"] == 0x1000


def test_optional_empty_sections_may_be_omitted_from_elf(tmp_path):
    report = measure(
        make_build(tmp_path, exclude_elf_optional=True, empty_iram_data=True)
    )

    assert report["static_internal_dram_bytes"] == 0x50
    assert report["static_internal_iram_bytes"] == 0x30


def test_nonempty_optional_section_missing_from_elf_fails(tmp_path):
    paths = make_build(tmp_path, exclude_elf_optional=True)

    with pytest.raises(budgets.BudgetError, match="ELF is missing map section .iram0.data"):
        measure(paths)


def test_delta_is_measured_against_base_build(tmp_path):
    base = measure(make_build(tmp_path / "base", firmware_size=100))
    current = measure(make_build(tmp_path / "current", firmware_size=110))

    changes = budgets.delta(current, base)

    assert changes["binary_bytes"] == 10
    assert changes["free_slot_bytes"] == -10
    assert changes["static_internal_dram_bytes"] == 0
    assert changes["static_internal_iram_bytes"] == 0


def write_configuration(tmp_path: Path, command: str, sdk: str) -> tuple[Path, Path]:
    compile_commands = tmp_path / "compile_commands.json"
    compile_commands.write_text(
        json.dumps([{"file": "src/main.cpp", "command": command}])
    )
    sdkconfig = tmp_path / "sdkconfig.h"
    sdkconfig.write_text(sdk)
    return compile_commands, sdkconfig


def test_effective_flags_and_precompiled_sdk_header_are_verified(tmp_path):
    compile_commands, sdkconfig = write_configuration(
        tmp_path,
        "xtensa-gcc -DPYXIS_TEST_HOOKS "
        "-DPYXIS_TEST_TCP_HOST=\"127.0.0.1\" -DPYXIS_TEST_TCP_PORT=\"9\" -c src/main.cpp",
        "#define CONFIG_IDF_TARGET_ESP32S3 1\n"
        "#define CONFIG_ESP32S3_SPIRAM_SUPPORT 1\n"
        "#define CONFIG_FREERTOS_HZ 1000\n",
    )

    result = budgets.verify_configuration(
        compile_commands,
        sdkconfig,
        budgets.TEST_DEFINES + ("PYXIS_TEST_TCP_HOST=127.0.0.1", "PYXIS_TEST_TCP_PORT=9"),
    )

    assert result["effective_defines"]["PYXIS_TEST_TCP_HOST"] == "127.0.0.1"
    assert result["sdk_defines"]["CONFIG_IDF_TARGET_ESP32S3"] == "1"


def test_dependency_manifest_is_not_mislabelled_with_parent_repository_head(tmp_path, monkeypatch):
    package = tmp_path / ".pio" / "libdeps" / "test" / "example"
    package.mkdir(parents=True)
    (package / "library.properties").write_text("name=example\nversion=1.2.3\n")

    def parent_repository_git(*args, **kwargs):
        return SimpleNamespace(stdout=f"{tmp_path}\n{'b' * 40}\n")

    monkeypatch.setattr(budgets.subprocess, "run", parent_repository_git)
    versions = budgets.collect_dependency_versions(tmp_path, "test")

    assert versions == {"example": {"source": "manifest", "version": "1.2.3"}}


def test_base_report_uses_the_resolved_partition_file(tmp_path):
    paths = make_build(tmp_path / "base")
    args = SimpleNamespace(base_build=str(tmp_path / "base"), baseline_report=None)

    report = budgets._base_report(args, paths["partitions"])

    assert report["binary_bytes"] == 0x1000


def test_missing_effective_flag_or_sdk_definition_fails_closed(tmp_path):
    compile_commands, sdkconfig = write_configuration(
        tmp_path, "xtensa-gcc -c src/main.cpp", "#define CONFIG_FREERTOS_HZ 1000\n"
    )

    with pytest.raises(budgets.BudgetError, match="effective compiler flags"):
        budgets.verify_configuration(compile_commands, sdkconfig, budgets.TEST_DEFINES)
    with pytest.raises(budgets.BudgetError, match="precompiled SDK definitions"):
        budgets.verify_configuration(compile_commands, sdkconfig, (), budgets.DEFAULT_SDK_DEFINES)


@pytest.mark.parametrize(
    "key",
    (
        "static_internal_dram_bytes",
        "static_internal_iram_bytes",
        "reserved_internal_dram_bytes",
        "static_allocated_internal_dram_bytes",
    ),
)
def test_no_regression_policy_rejects_memory_growth(tmp_path, key):
    base = measure(make_build(tmp_path / "base"))
    current = measure(make_build(tmp_path / "current"))
    current[key] += 1

    with pytest.raises(budgets.BudgetError, match=f"memory regression.*{key}"):
        budgets.enforce_no_regressions(current, base)


def test_no_regression_policy_requires_a_base_report(tmp_path):
    current = measure(make_build(tmp_path))

    with pytest.raises(budgets.BudgetError, match="requires a base"):
        budgets.enforce_no_regressions(current, None)


def test_cli_fails_closed_for_regression_and_missing_base(tmp_path, capsys):
    make_build(tmp_path / "base")
    current = make_build(tmp_path / "current", bss_size=0x31)
    common = [
        "--root", str(tmp_path),
        "--environment", "tdeck",
        "--firmware", str(current["firmware"]),
        "--elf", str(current["elf"]),
        "--map", str(current["map"]),
        "--partitions", str(current["partitions"]),
        "--require-no-regression",
    ]

    assert budgets.main(common + ["--base-build", str(tmp_path / "base")]) == 1
    assert "memory regression" in capsys.readouterr().err
    assert budgets.main(common) == 1
    assert "requires a base" in capsys.readouterr().err
