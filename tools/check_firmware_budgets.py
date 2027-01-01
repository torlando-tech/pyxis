#!/usr/bin/env python3
"""Check OTA capacity and static internal RAM use in a linked ESP32 build.

The memory numbers in this tool are linker/ELF static allocations.  They are
not runtime heap high-water marks.  Configuration checks deliberately use the
compile database and the SDK header shipped with the precompiled Arduino SDK;
``sdkconfig.defaults`` is not evidence for either one.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass
from typing import Callable, Iterable, Sequence


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SDK_DEFINES = (
    "CONFIG_IDF_TARGET_ESP32S3=1",
    "CONFIG_ESP32S3_SPIRAM_SUPPORT=1",
    "CONFIG_FREERTOS_HZ=1000",
)
TEST_DEFINES = (
    "PYXIS_TEST_HOOKS",
    "PYXIS_TEST_TCP_HOST",
    "PYXIS_TEST_TCP_PORT",
)
REQUIRED_MAP_SECTIONS = (
    ".dram0.data",
    ".dram0.bss",
    ".iram0.vectors",
    ".iram0.text",
)
NON_ALLOC_MARKERS = {".dram0.heap_start", ".iram0.text_end"}
# The ESP32 linker uses this NOBITS fill area to align the IRAM/DRAM layouts.
# It is a reservation, not initialized data or BSS, so report it separately.
RESERVED_DRAM_SECTIONS = {".dram0.dummy"}

# The known-good base build is the policy boundary: any increase in static
# internal memory is a regression, without introducing a new numeric allowance.
MEMORY_REGRESSION_KEYS = (
    "static_internal_dram_bytes",
    "static_internal_iram_bytes",
    "reserved_internal_dram_bytes",
    "static_allocated_internal_dram_bytes",
)


class BudgetError(RuntimeError):
    """An input is missing, inconsistent, or outside its hard budget."""


@dataclass(frozen=True)
class Section:
    name: str
    address: int
    size: int
    flags: int = 0


@dataclass(frozen=True)
class Region:
    origin: int
    length: int


def _integer(value: str) -> int:
    try:
        return int(value.strip(), 0)
    except ValueError as exc:
        raise BudgetError(f"invalid integer {value!r}") from exc


def read_partitions(path: Path) -> dict[str, dict[str, int | str]]:
    """Read both OTA app slots; capacity is the smaller slot, not one slot's size."""
    slots: dict[str, dict[str, int | str]] = {}
    with path.open(newline="") as stream:
        for row in csv.reader(stream):
            if not row or not row[0].strip() or row[0].lstrip().startswith("#"):
                continue
            fields = [field.strip() for field in row]
            if len(fields) < 5:
                raise BudgetError(f"malformed partition row in {path}: {row!r}")
            name, kind, subtype, offset, size = fields[:5]
            if kind != "app" or subtype not in {"ota_0", "ota_1"}:
                continue
            if subtype in slots:
                raise BudgetError(f"duplicate OTA slot {subtype} in {path}")
            slot_size = _integer(size)
            if slot_size <= 0:
                raise BudgetError(f"OTA slot {name} has non-positive size")
            slots[subtype] = {
                "name": name,
                "subtype": subtype,
                "offset": _integer(offset),
                "size": slot_size,
            }
    missing = {"ota_0", "ota_1"} - set(slots)
    if missing:
        raise BudgetError(f"missing OTA slots in {path}: {', '.join(sorted(missing))}")
    return slots


def _read_exact(stream, length: int, description: str) -> bytes:
    data = stream.read(length)
    if len(data) != length:
        raise BudgetError(f"truncated {description}")
    return data


def read_elf_sections(path: Path) -> list[Section]:
    """Read section headers without depending on a host binutils installation."""
    with path.open("rb") as stream:
        ident = _read_exact(stream, 16, f"ELF header in {path}")
        if ident[:4] != b"\x7fELF" or ident[4] not in (1, 2) or ident[5] not in (1, 2):
            raise BudgetError(f"unsupported ELF header in {path}")
        endian = "<" if ident[5] == 1 else ">"
        if ident[4] == 2:
            values = struct.unpack(
                endian + "HHIQQQIHHHHHH", _read_exact(stream, 48, f"ELF64 header in {path}")
            )
            section_format = endian + "IIQQQQIIQQ"
            section_size = struct.calcsize(section_format)
        else:
            values = struct.unpack(
                endian + "HHIIIIIHHHHHH", _read_exact(stream, 36, f"ELF32 header in {path}")
            )
            section_format = endian + "IIIIIIIIII"
            section_size = struct.calcsize(section_format)
        section_offset = values[5]
        entry_size = values[10]
        section_count = values[11]
        string_index = values[12]
        if not section_offset or entry_size < section_size:
            raise BudgetError(f"missing ELF section table in {path}")
        if section_count > 1_000_000:
            raise BudgetError(f"implausible ELF section count in {path}")

        def raw_section(index: int) -> tuple:
            stream.seek(section_offset + index * entry_size)
            return struct.unpack(
                section_format,
                _read_exact(stream, section_size, f"ELF section header in {path}"),
            )

        if section_count == 0:
            section_count = raw_section(0)[5]
        if string_index == 0xFFFF:
            string_index = raw_section(0)[6]
        if section_count <= 0 or string_index >= section_count:
            raise BudgetError(f"invalid ELF section indices in {path}")
        raw_sections = [raw_section(index) for index in range(section_count)]
        string_section = raw_sections[string_index]
        stream.seek(string_section[4])
        strings = _read_exact(stream, string_section[5], f"ELF section names in {path}")
        sections: list[Section] = []
        for raw in raw_sections:
            name_offset = raw[0]
            if name_offset >= len(strings):
                raise BudgetError(f"invalid ELF section name offset in {path}")
            end = strings.find(b"\0", name_offset)
            if end < 0:
                raise BudgetError(f"unterminated ELF section name in {path}")
            name = strings[name_offset:end].decode("utf-8", "replace")
            sections.append(Section(name=name, address=raw[3], size=raw[5], flags=raw[2]))
        return sections


_REGION_RE = re.compile(
    r"^(?P<name>(?:dram0_0_seg|iram0_0_seg))\s+"
    r"0x(?P<origin>[0-9a-fA-F]+)\s+0x(?P<length>[0-9a-fA-F]+)\s+[xrw]+\s*$"
)
_SECTION_RE = re.compile(
    r"^(?P<name>\.(?:dram0|iram0)\.[A-Za-z0-9_.-]+|\.noinit)\s+"
    r"0x(?P<address>[0-9a-fA-F]+)\s+0x(?P<size>[0-9a-fA-F]+)"
    r"(?:\s+load address 0x[0-9a-fA-F]+)?\s*$"
)


def read_map_sections(path: Path) -> tuple[dict[str, Region], dict[str, Section]]:
    """Read the linker memory regions and output-section table from a map file."""
    regions: dict[str, Region] = {}
    sections: dict[str, Section] = {}
    with path.open(errors="replace") as stream:
        for line in stream:
            line = line.rstrip("\n")
            region_match = _REGION_RE.match(line)
            if region_match:
                regions[region_match.group("name")] = Region(
                    int(region_match.group("origin"), 16),
                    int(region_match.group("length"), 16),
                )
                continue
            section_match = _SECTION_RE.match(line)
            if not section_match:
                continue
            section = Section(
                name=section_match.group("name"),
                address=int(section_match.group("address"), 16),
                size=int(section_match.group("size"), 16),
            )
            previous = sections.get(section.name)
            if previous is not None and previous != section:
                raise BudgetError(f"conflicting map entries for {section.name} in {path}")
            sections[section.name] = section
    missing_regions = {"dram0_0_seg", "iram0_0_seg"} - set(regions)
    if missing_regions:
        raise BudgetError(f"missing linker memory regions in {path}: {', '.join(sorted(missing_regions))}")
    missing_sections = set(REQUIRED_MAP_SECTIONS) - set(sections)
    if missing_sections:
        raise BudgetError(f"missing section data in {path}: {', '.join(sorted(missing_sections))}")
    return regions, sections


def _inside(section: Section, region: Region) -> bool:
    end = section.address + section.size
    return region.origin <= section.address and end <= region.origin + region.length


def _static_usage(
    sections: Iterable[Section], regions: dict[str, Region]
) -> tuple[dict[str, int], dict[str, int]]:
    dram: dict[str, int] = {}
    iram: dict[str, int] = {}
    for section in sections:
        # Empty output sections do not allocate RAM and may be omitted from ELF.
        if section.size == 0 or section.name in NON_ALLOC_MARKERS:
            continue
        if section.name.startswith(".dram0."):
            if section.size and not _inside(section, regions["dram0_0_seg"]):
                raise BudgetError(f"DRAM section {section.name} lies outside its linker region")
            dram[section.name] = section.size
        elif section.name.startswith(".iram0."):
            if section.size and not _inside(section, regions["iram0_0_seg"]):
                raise BudgetError(f"IRAM section {section.name} lies outside its linker region")
            iram[section.name] = section.size
        elif section.name == ".noinit" and _inside(section, regions["dram0_0_seg"]):
            dram[section.name] = section.size
    return dram, iram


def _compare_sections(
    map_sections: dict[str, Section], elf_sections: Sequence[Section]
) -> None:
    elf_by_name = {section.name: section for section in elf_sections}
    for name in REQUIRED_MAP_SECTIONS:
        elf_section = elf_by_name.get(name)
        if elf_section is None:
            raise BudgetError(f"missing ELF section data: {name}")
        map_section = map_sections[name]
        if (map_section.address, map_section.size) != (elf_section.address, elf_section.size):
            raise BudgetError(f"ELF/map mismatch for {name}")
    for name, map_section in map_sections.items():
        elf_section = elf_by_name.get(name)
        if elf_section is None:
            if name not in REQUIRED_MAP_SECTIONS and map_section.size == 0:
                continue
            raise BudgetError(f"ELF is missing map section {name}")
        if (map_section.address, map_section.size) != (elf_section.address, elf_section.size):
            raise BudgetError(f"ELF/map mismatch for {name}")


def measure_build(
    firmware: Path, elf: Path, map_path: Path, partitions: Path
) -> dict:
    """Measure one build and fail closed on missing or overflowing inputs."""
    slots = read_partitions(partitions)
    capacity = min(int(slot["size"]) for slot in slots.values())
    try:
        binary_bytes = firmware.stat().st_size
    except OSError as exc:
        raise BudgetError(f"missing firmware binary {firmware}") from exc
    if binary_bytes <= 0:
        raise BudgetError(f"empty firmware binary {firmware}")
    if binary_bytes > capacity:
        raise BudgetError(
            f"firmware slot overflow: {binary_bytes} bytes exceeds "
            f"the smallest OTA slot ({capacity} bytes)"
        )

    regions, map_sections = read_map_sections(map_path)
    elf_sections = read_elf_sections(elf)
    _compare_sections(map_sections, elf_sections)
    map_dram, map_iram = _static_usage(map_sections.values(), regions)
    elf_dram, elf_iram = _static_usage(elf_sections, regions)
    if map_dram != elf_dram or map_iram != elf_iram:
        raise BudgetError("ELF and map static internal RAM totals do not match")
    dram_bytes = sum(
        size for name, size in map_dram.items() if name not in RESERVED_DRAM_SECTIONS
    )
    reserved_dram_bytes = sum(
        size for name, size in map_dram.items() if name in RESERVED_DRAM_SECTIONS
    )
    iram_bytes = sum(map_iram.values())
    return {
        "schema": 1,
        "binary_bytes": binary_bytes,
        "app_capacity_bytes": capacity,
        "free_slot_bytes": capacity - binary_bytes,
        "ota_slots": slots,
        "static_internal_dram_bytes": dram_bytes,
        "static_internal_iram_bytes": iram_bytes,
        "reserved_internal_dram_bytes": reserved_dram_bytes,
        "static_allocated_internal_dram_bytes": dram_bytes + reserved_dram_bytes,
        "static_sections": {"dram": map_dram, "iram": map_iram},
        "linker_regions": {
            name: {"origin": region.origin, "length": region.length}
            for name, region in regions.items()
        },
        "measurement": (
            "static allocated ELF sections cross-checked with the linker map; "
            "DRAM dummy fill is reported separately as a reservation; "
            "runtime heap peaks are not measured"
        ),
    }


def delta(current: dict, base: dict) -> dict[str, int]:
    keys = (
        "binary_bytes",
        "free_slot_bytes",
        "static_internal_dram_bytes",
        "static_internal_iram_bytes",
        "static_allocated_internal_dram_bytes",
    )
    try:
        changes = {key: int(current[key]) - int(base[key]) for key in keys}
        if "reserved_internal_dram_bytes" in current or "reserved_internal_dram_bytes" in base:
            changes["reserved_internal_dram_bytes"] = int(
                current.get("reserved_internal_dram_bytes", 0)
            ) - int(base.get("reserved_internal_dram_bytes", 0))
        return changes
    except (KeyError, TypeError, ValueError) as exc:
        raise BudgetError("baseline report lacks required budget measurements") from exc


def enforce_no_regressions(current: dict, base: dict | None) -> dict[str, int]:
    """Fail when current static memory usage exceeds the known-good base."""
    if base is None:
        raise BudgetError("memory regression check requires a base report")
    changes = delta(current, base)
    regressions = {
        key: changes[key]
        for key in MEMORY_REGRESSION_KEYS
        if changes.get(key, 0) > 0
    }
    if regressions:
        details = ", ".join(f"{key}=+{value}" for key, value in regressions.items())
        raise BudgetError(f"memory regression vs base: {details}")
    return changes


def _compile_tokens(entry: dict) -> list[str]:
    if entry.get("arguments"):
        return [str(token) for token in entry["arguments"]]
    command = entry.get("command", "")
    if not command:
        raise BudgetError("compile database entry has no command")
    return shlex.split(command)


def _defines(tokens: Sequence[str]) -> dict[str, str | None]:
    result: dict[str, str | None] = {}
    index = 0
    while index < len(tokens):
        token = tokens[index]
        raw = None
        if token == "-D" and index + 1 < len(tokens):
            index += 1
            raw = tokens[index]
        elif token.startswith("-D") and len(token) > 2:
            raw = token[2:]
        if raw is not None:
            name, separator, value = raw.partition("=")
            result[name] = value.strip("\"'") if separator else None
        index += 1
    return result


def _requirement(value: str) -> tuple[str, str | None]:
    name, separator, expected = value.partition("=")
    if not name:
        raise BudgetError(f"invalid definition requirement {value!r}")
    return name, expected if separator else None


def _sdk_defines(path: Path) -> dict[str, str | None]:
    definitions: dict[str, str | None] = {}
    with path.open(errors="replace") as stream:
        for line in stream:
            match = re.match(r"\s*#define\s+([A-Za-z_]\w*)(?:\s+(.*?))?\s*$", line)
            if match:
                definitions[match.group(1)] = match.group(2)
    return definitions


def verify_configuration(
    compile_commands: Path,
    sdkconfig_header: Path,
    required_defines: Sequence[str] = (),
    required_sdk_defines: Sequence[str] = DEFAULT_SDK_DEFINES,
) -> dict:
    """Verify effective compiler definitions and the actual precompiled SDK header."""
    try:
        commands = json.loads(compile_commands.read_text())
    except (OSError, json.JSONDecodeError) as exc:
        raise BudgetError(f"missing or invalid compile database {compile_commands}") from exc
    if not isinstance(commands, list):
        raise BudgetError(f"compile database {compile_commands} is not a list")
    main_entries = [
        entry
        for entry in commands
        if isinstance(entry, dict)
        and str(entry.get("file", "")).replace("\\", "/").endswith("src/main.cpp")
    ]
    if not main_entries:
        raise BudgetError(f"compile database has no src/main.cpp entry: {compile_commands}")
    entry = main_entries[0]
    tokens = _compile_tokens(entry)
    effective = _defines(tokens)
    required = dict(_requirement(value) for value in required_defines)
    mismatches = []
    for name, expected in required.items():
        if name not in effective:
            mismatches.append(f"missing {name}")
        elif expected is not None and effective[name] != expected:
            mismatches.append(f"{name}={effective[name]!r}, expected {expected!r}")
    if mismatches:
        raise BudgetError("effective compiler flags failed: " + "; ".join(mismatches))

    try:
        sdk = _sdk_defines(sdkconfig_header)
    except OSError as exc:
        raise BudgetError(f"missing precompiled SDK header {sdkconfig_header}") from exc
    sdk_required = dict(_requirement(value) for value in required_sdk_defines)
    sdk_mismatches = []
    for name, expected in sdk_required.items():
        if name not in sdk:
            sdk_mismatches.append(f"missing {name}")
        elif expected is not None and sdk[name] != expected:
            sdk_mismatches.append(f"{name}={sdk[name]!r}, expected {expected!r}")
    if sdk_mismatches:
        raise BudgetError(
            "precompiled SDK definitions failed: " + "; ".join(sdk_mismatches)
        )
    return {
        "compile_database": str(compile_commands),
        "main_compile_command": entry.get("command")
        or shlex.join(_compile_tokens(entry)),
        "effective_defines": {name: effective.get(name) for name in required},
        "sdkconfig_header": str(sdkconfig_header),
        "sdk_defines": {name: sdk.get(name) for name in sdk_required},
    }


def discover_sdkconfig_header(root: Path) -> Path:
    """Locate the SDK header used by the selected precompiled Arduino variant."""
    config = (root / "platformio.ini").read_text()
    memory = re.search(r"^board_build\.arduino\.memory_type\s*=\s*(\S+)", config, re.M)
    variant = memory.group(1) if memory else "qio_opi"
    core = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
    candidate = (
        core
        / "packages"
        / "framework-arduinoespressif32"
        / "tools"
        / "sdk"
        / "esp32s3"
        / variant
        / "include"
        / "sdkconfig.h"
    )
    if not candidate.is_file():
        raise BudgetError(f"precompiled SDK header not found: {candidate}")
    return candidate


def collect_dependency_versions(root: Path, environment: str) -> dict[str, dict[str, str]]:
    """Record resolved VCS revisions or package manifest versions for crash decoding."""
    libdeps = root / ".pio" / "libdeps" / environment
    if not libdeps.is_dir():
        raise BudgetError(f"missing dependency directory {libdeps}")
    result: dict[str, dict[str, str]] = {}
    for package in sorted(libdeps.iterdir()):
        if not package.is_dir():
            continue
        try:
            git_output = subprocess.run(
                ["git", "-C", str(package), "rev-parse", "--show-toplevel", "HEAD"],
                check=True,
                capture_output=True,
                text=True,
                timeout=10,
            ).stdout.splitlines()
            if (
                len(git_output) == 2
                and Path(git_output[0]).resolve() == package.resolve()
            ):
                revision = git_output[1]
            else:
                revision = ""
        except (OSError, subprocess.SubprocessError):
            revision = ""
        if revision:
            result[package.name] = {"source": "git", "revision": revision}
            continue
        version = None
        for manifest_name in (".piopm", "library.json", "package.json"):
            manifest = package / manifest_name
            if not manifest.is_file():
                continue
            try:
                data = json.loads(manifest.read_text())
            except (OSError, json.JSONDecodeError) as exc:
                raise BudgetError(f"invalid dependency manifest {manifest}") from exc
            if data.get("version"):
                version = str(data["version"])
                break
        if not version:
            properties = package / "library.properties"
            if properties.is_file():
                for line in properties.read_text(errors="replace").splitlines():
                    key, separator, value = line.partition("=")
                    if separator and key.strip() == "version" and value.strip():
                        version = value.strip()
                        break
        if not version:
            raise BudgetError(f"cannot determine dependency version for {package}")
        result[package.name] = {"source": "manifest", "version": version}
    if not result:
        raise BudgetError(f"no dependency versions found in {libdeps}")
    return result


def write_metadata(
    directory: Path,
    build_sha: str,
    environment: str,
    configuration: dict,
    root: Path,
) -> None:
    if not re.fullmatch(r"[0-9a-fA-F]{7,64}", build_sha):
        raise BudgetError("metadata requires a full or abbreviated hexadecimal build SHA")
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "build-sha.txt").write_text(build_sha + "\n")
    (directory / "build-flags.txt").write_text(configuration["main_compile_command"] + "\n")
    compile_database = Path(configuration["compile_database"])
    if compile_database.is_file():
        shutil.copyfile(compile_database, directory / "compile-commands.json")
    dependencies = collect_dependency_versions(root, environment)
    metadata = {
        "build_sha": build_sha,
        "environment": environment,
        "effective_defines": configuration["effective_defines"],
        "sdk_defines": configuration["sdk_defines"],
        "dependencies": dependencies,
    }
    (directory / "dependency-versions.json").write_text(
        json.dumps(dependencies, indent=2, sort_keys=True) + "\n"
    )
    (directory / "build-metadata.json").write_text(
        json.dumps(metadata, indent=2, sort_keys=True) + "\n"
    )


def _base_report(args: argparse.Namespace, partitions: Path) -> dict | None:
    if args.base_build:
        base = Path(args.base_build)
        return measure_build(
            base / "firmware.bin",
            base / "firmware.elf",
            base / "firmware.map",
            partitions,
        )
    if args.baseline_report:
        try:
            return json.loads(Path(args.baseline_report).read_text())
        except (OSError, json.JSONDecodeError) as exc:
            raise BudgetError(f"invalid baseline report {args.baseline_report}") from exc
    return None


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--environment", default="tdeck-test")
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--map", dest="map_path", type=Path)
    parser.add_argument("--partitions", type=Path)
    parser.add_argument("--compile-commands", type=Path)
    parser.add_argument("--sdkconfig-header", type=Path)
    parser.add_argument("--verify-configuration", action="store_true")
    parser.add_argument("--require-define", action="append", default=[])
    parser.add_argument("--require-sdk-define", action="append", default=[])
    parser.add_argument("--base-build", help="directory containing the base firmware.bin/ELF/map")
    parser.add_argument("--baseline-report", help="known-good JSON report for delta accounting")
    parser.add_argument("--report", type=Path, help="write the JSON report to this path")
    parser.add_argument(
        "--require-no-regression",
        action="store_true",
        help="fail if static internal memory exceeds the known-good base report",
    )
    parser.add_argument("--metadata-dir", type=Path, help="stage private crash-decoding metadata")
    parser.add_argument("--build-sha")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    root = args.root.resolve()
    build = root / ".pio" / "build" / args.environment
    firmware = args.firmware or build / "firmware.bin"
    elf = args.elf or build / "firmware.elf"
    map_path = args.map_path or build / "firmware.map"
    partitions = args.partitions or root / "partitions.csv"
    try:
        report = measure_build(firmware, elf, map_path, partitions)
        report["environment"] = args.environment
        base = _base_report(args, partitions)
        if base is not None:
            report["delta_vs_base"] = delta(report, base)
        if args.require_no_regression:
            enforce_no_regressions(report, base)
            report["memory_regression_check"] = "passed"
        verify = args.verify_configuration or args.environment == "tdeck-test" or bool(args.metadata_dir)
        configuration = None
        if verify:
            compile_commands = args.compile_commands or root / "compile_commands.json"
            sdkconfig = args.sdkconfig_header or discover_sdkconfig_header(root)
            required = list(TEST_DEFINES) if args.environment == "tdeck-test" else []
            required.extend(args.require_define)
            sdk_required = list(DEFAULT_SDK_DEFINES) + args.require_sdk_define
            configuration = verify_configuration(
                compile_commands, sdkconfig, required, sdk_required
            )
            report["configuration"] = configuration
        if args.metadata_dir:
            if not args.build_sha:
                raise BudgetError("--metadata-dir requires --build-sha")
            if configuration is None:
                raise BudgetError("metadata requires effective flag verification")
            write_metadata(args.metadata_dir, args.build_sha, args.environment, configuration, root)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
        else:
            print(json.dumps(report, indent=2, sort_keys=True))
        for key in (
            "binary_bytes",
            "app_capacity_bytes",
            "free_slot_bytes",
            "static_internal_dram_bytes",
            "static_internal_iram_bytes",
            "reserved_internal_dram_bytes",
        ):
            print(f"{key}={report[key]}")
        if "delta_vs_base" in report:
            for key, value in report["delta_vs_base"].items():
                print(f"delta_vs_base_{key}={value}")
        return 0
    except (BudgetError, OSError) as exc:
        print(f"firmware budget failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
