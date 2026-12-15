"""Smoke-test optional resources on both standard x86 chipsets."""
import json
import subprocess
import sys


def check(machine):
    args = [*sys.argv[1:], "-display", "none", "-nodefaults", "-S",
            "-machine", machine + ",fygo-sio=46,fygo-hwm=656,"
            "fygo-gpio-page=0xfd000000,fygo-pm1=6144", "-qmp", "stdio"]
    commands = [{"execute": "qmp_capabilities"}]
    for prop in ("fygo-sio", "fygo-hwm", "fygo-gpio-page", "fygo-pm1"):
        commands.append({"execute": "qom-get", "arguments": {
            "path": "/machine", "property": prop}})
    commands.append({"execute": "quit"})
    result = subprocess.run(args, input="".join(json.dumps(c) + "\n" for c in commands),
                            text=True, capture_output=True, timeout=20)
    assert result.returncode == 0, result.stderr
    replies = [json.loads(line) for line in result.stdout.splitlines()]
    values = [r["return"] for r in replies if "return" in r]
    assert values[1:5] == [46, 656, 0xfd000000, 6144], replies


if __name__ == "__main__":
    for chipset in ("pc-q35-11.0", "pc-i440fx-11.0"):
        check(chipset)
