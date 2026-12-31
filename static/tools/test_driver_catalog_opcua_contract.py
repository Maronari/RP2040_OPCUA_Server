#!/usr/bin/env python3
"""Fail-closed check that every services/driver_catalog.h resource type has
a corresponding JSON wire-name mapping in opcua_model/src/model_configuration.c.

Check the enum against the wire names, then compile the two bounded
formatters with the descriptor catalog. The original issue was that
model_driver_resource_type_to_string() silently fell behind
driver_catalog_resource_type_t as v0.5.1 added six new resource types
(SPI_CHIP_SELECT/SPI_PERIPHERAL/AD5422_CHANNEL/MAX22190_CHANNEL/
IPS2050_CHANNEL/UIC_CHANNEL), so every new industrial driver's resource
claims were reported as "none" through the existing
Device.Compatibility.SupportedDrivers OPC UA exposure without anything
catching it. This test exists so the next new resource type cannot drift
the same way.
"""

from __future__ import annotations

import json
import pathlib
import subprocess
import tempfile
import re
import sys


ROOT = pathlib.Path(__file__).resolve().parents[2]
DRIVER_CATALOG_HEADER = ROOT / "services" / "include" / "services" / "driver_catalog.h"
MODEL_CONFIGURATION_SOURCE = ROOT / "opcua_model" / "src" / "model_configuration.c"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"driver-catalog-opcua-contract: FAIL: {message}")


def check_buffers(source: str) -> None:
    # Exercise the actual OPC UA formatters with every installed descriptor.
    descriptors = json.loads((ROOT / "static/host_descriptors/driver_descriptors.json").read_text(
        encoding="utf-8"))["drivers"]
    rows = []
    for item in descriptors:
        template = item["defaultChannelTemplate"]
        rows.append('{.driver_id=%d, .name=%s, .default_unit=%s, .analog=%s}' % (
            item["driverId"], json.dumps(item["name"]), json.dumps(template["unit"]),
            "true" if template["kind"] == "analog" else "false"))
    functions = source[source.index("bool model_format_channel_config_json("):
                       source.index("UA_StatusCode model_get_channel_config(")]
    export = (ROOT / "services/src/config_export_service.c").read_text(encoding="utf-8")
    functions = export[export.index("typedef struct"):export.index("static void append_profile_channels(")] + functions
    with tempfile.TemporaryDirectory(prefix="catalog-format-") as directory:
        path = pathlib.Path(directory)
        harness = path / "format.c"
        harness.write_text('''
#include "services/config_service.h"
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
static const driver_catalog_entry_t entries[] = {
''' + ",\n".join(rows) + '''
};
size_t driver_catalog_count(void) { return sizeof(entries) / sizeof(entries[0]); }
const driver_catalog_entry_t *driver_catalog_get_by_index(size_t i) { return entries + i; }
const driver_catalog_entry_t *driver_catalog_get_by_id(uint8_t id)
{
    for (size_t i = 0; i < driver_catalog_count(); i++)
        if (entries[i].driver_id == id) return &entries[i];
    return NULL;
}
''' + functions + '''
int main(void)
{
    char catalog[768], slot[512];
    assert(model_format_driver_catalog_json(catalog, sizeof(catalog)));
    puts(catalog);
    assert(!model_format_driver_catalog_json(catalog, strlen(catalog)));
    config_channel_definition_t c = {.in_use=1, .driver_id=11, .source_index=7};
    c.name[0] = 34;
    c.name[1] = 92;
    c.settings.scale = 1e-7;
    c.settings.offset = DBL_MAX;
    assert(model_format_channel_config_json(15, &c, slot, sizeof(slot)));
    puts(slot);
    size_t n = strlen(slot);
    assert(model_format_channel_config_json(15, &c, slot, n + 1));
    assert(!model_format_channel_config_json(15, &c, slot, n));
    c.driver_id = 12;
    assert(model_format_channel_config_json(15, &c, slot, sizeof(slot)));
    assert(!model_format_channel_config_json(15, &c, slot, strlen(slot)));
    assert(model_format_channel_config_json(15, &c, slot, sizeof(slot)));
    puts(slot);
    return 0;
}
''', encoding="utf-8")
        exe = path / "format.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-I" + str(ROOT / "services/include"), str(harness), "-o", str(exe)], check=True)
        catalog, slot, tcp = subprocess.check_output([str(exe)], text=True).splitlines()
        require([entry["id"] for entry in json.loads(catalog)] == [entry["driverId"] for entry in descriptors],
                "catalog truncated")
        require(json.loads(tcp)["driver"] == "modbus_tcp", "bad TCP slot descriptor")
        fields = json.loads(slot)
        require(set(fields) == {"slot", "inUse", "enabled", "driverId", "driver", "sourceIndex",
                                "sourceFlags", "id", "name", "unit", "samplePeriodMs", "publishPeriodMs",
                                "historyIntervalMs", "scale", "offset", "warningThreshold", "criticalThreshold"},
                "slot field contract changed")
        require(fields["name"] == chr(34) + chr(92) and fields["scale"] == 1e-7, "slot JSON lost data")
        require(fields["driver"] == "modbus_rtu", "bad RTU slot descriptor")


def main() -> int:
    header_text = DRIVER_CATALOG_HEADER.read_text(encoding="utf-8")
    enum_match = re.search(
        r"typedef enum\s*\{(.*?)\}\s*driver_catalog_resource_type_t;",
        header_text,
        re.DOTALL,
    )
    require(enum_match is not None, "could not locate driver_catalog_resource_type_t enum body")
    enum_body = enum_match.group(1)
    resource_types = sorted(set(re.findall(r"\bDRIVER_CATALOG_RESOURCE_[A-Z0-9_]+\b", enum_body)))
    require(len(resource_types) >= 9, f"expected at least 9 resource types, found {len(resource_types)}")

    source_text = MODEL_CONFIGURATION_SOURCE.read_text(encoding="utf-8")
    missing = [
        name for name in resource_types
        if f"case {name}:" not in source_text
    ]
    require(
        not missing,
        "model_driver_resource_type_to_string() (opcua_model/src/model_configuration.c) "
        f"has no case for: {', '.join(missing)} -- every driver_catalog_resource_type_t "
        "value must map to a JSON wire name or SupportedDrivers silently reports \"none\"",
    )

    check_buffers(source_text)
    print(f"driver-catalog-opcua-contract: PASS ({len(resource_types)} resource types mapped)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
