#!/usr/bin/env python3
"""Decode the verified Android preview mode from a PJE110 sensor module.

Pass the module copied from /odm/lib64/camera. The script writes JSON to
stdout. Register tables are decoded from the input and stay out of the repo.
"""

import argparse
import hashlib
import json
import struct
from pathlib import Path


MODULES = {
    "5b3ea9a09e6ab5b95bb2b54c5c0a3d397dec6799c6471f4da6a60ea4b56ea591":
        ("imx890", 0x1A, 0x0016, 0x0890, 4096, 3072, 1, 3, 46),
    "7886c85446cbf86eabfebbc6bcfba318d353ccd4a506acf54fa2425ea1a75768":
        ("s5k3p9", 0x10, 0x0000, 0x3109, 2304, 1728, 1, 4, 28),
    "10491acc73ca8366615ea8cabcb57c00a000a0e3711247c8dee2440ba0e20c21":
        ("imx355", 0x1A, 0x0016, 0x0355, 3264, 2448, 0, 4, 32),
}
SECTION = struct.Struct("<III")
SYMBOL = struct.Struct("<I32s6I")
REGISTER = struct.Struct("<10I")
POWER = struct.Struct("<III")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def words(data):
    return tuple(value for value, in struct.iter_unpack("<I", data))


def decode(blob):
    digest = hashlib.sha256(blob).hexdigest()
    require(digest in MODULES, f"Unrecognized Aston camera module SHA-256 {digest}")
    sensor, address, chip_register, chip_id, width, height, mode_index, lanes, settle = MODULES[digest]
    table_at, section_count = struct.unpack_from("<II", blob, 0xA0)
    sections = dict(
        (kind, (offset, length))
        for kind, offset, length in SECTION.iter_unpack(
            blob[table_at:table_at + section_count * SECTION.size]
        )
    )
    symbols_at, symbols_size = sections[0]
    data_at, _ = sections[1]
    symbols = {
        index: (label.rstrip(b"\0").decode(), blob[data_at + offset:data_at + offset + size])
        for index, label, _, _, _, offset, size, _ in SYMBOL.iter_unpack(
            blob[symbols_at:symbols_at + symbols_size]
        )
    }

    def symbol(index, label):
        name, data = symbols[index]
        require(name == label, f"Expected {label} at symbol {index}, got {name}")
        return data

    def register_writes(index):
        for fields in REGISTER.iter_unpack(symbol(index, "regSetting")):
            slave, slave_ref, register, flag, data_ref, addr_size, data_size, op, count, delay_ref = fields
            require(
                (slave, flag, addr_size, op, count) == (0, 1, 2, 0, 1)
                and data_size in (1, 2) and not symbol(slave_ref, "slaveAddr"),
                f"Unsupported register operation at 0x{register:04x}",
            )
            (value,) = words(symbol(data_ref, "registerData"))
            (delay_us,) = words(symbol(delay_ref, "delayUs"))
            yield {"register": register, "value": value, "value_bytes": data_size, "delay_us": delay_us}

    driver = words(symbol(1, "sensorDriverData"))
    require(driver[11] == address << 1 and driver[14:16] == (chip_register, chip_id),
            "Probe fields differ from the observed Android sensor")
    power_up_count, power_up_ref, power_down_count, power_down_ref = driver[25:29]
    power_up = list(POWER.iter_unpack(symbol(power_up_ref, "powerSetting")))
    power_down = list(POWER.iter_unpack(symbol(power_down_ref, "powerSetting")))
    require(len(power_up) == power_up_count and len(power_down) == power_down_count,
            "Power sequence count mismatch")
    modes = words(symbol(driver[0x118 // 4], "resolutionInfo"))
    mode_count, modes_ref = modes[-2:]
    mode_words = words(symbol(modes_ref, "resolutionData"))
    mode_size, extra = divmod(len(mode_words), mode_count)
    require(not extra and mode_count > mode_index, "Preview mode missing")
    preview = mode_words[mode_index * mode_size:(mode_index + 1) * mode_size]
    require((preview[23], preview[26], preview[27]) == (lanes, settle, int(lanes == 3)),
            "CSI lane count, settle count or PHY type differs from the observed mode")
    streams = words(symbol(preview[0x24 // 4], "streamConfiguration"))
    require((streams[2], streams[5], streams[6], streams[7]) == (0x2B, width, height, 10),
            "Expected the observed RAW10 preview format")

    init = words(symbol(driver[0x1E8 // 4], "initSettings"))
    writes = {
        "initialize": list(register_writes(init[-1])),
        "preview_mode": list(register_writes(preview[0x7C // 4])),
        "stream_on": list(register_writes(driver[0x1A8 // 4])),
        "stream_off": list(register_writes(driver[0x1B0 // 4])),
    }
    mode_bytes = {}
    for entry in writes["preview_mode"]:
        for offset, value in enumerate(entry["value"].to_bytes(entry["value_bytes"], "big")):
            mode_bytes[entry["register"] + offset] = value
    output_size = tuple(
        (mode_bytes[reg] << 8) | mode_bytes[reg + 1]
        for reg in (0x034C, 0x034E)
    )
    require(output_size == (width, height), "Programmed output size differs from the preview stream")

    return {
        "module_sha256": digest,
        "sensor": sensor,
        "i2c_address": address,
        "chip_id_register": chip_register,
        "chip_id": chip_id,
        "power_field_order": ["setting_kind", "value", "delay_ms"],
        "power_up": power_up,
        "power_down": power_down,
        "preview": {"mode_index": mode_index, "width": width, "height": height, "format": "RAW10"},
        "writes": writes,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(decode(args.module.read_bytes()), indent=2))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
