#!/usr/bin/env python3
import subprocess
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: systemc_multiclock_trace_test.py <systemc_machine> <vcd-stem>", file=sys.stderr)
        return 2
    machine, stem = sys.argv[1], sys.argv[2]
    result = subprocess.run(
        [machine, "--clock-mode", "multi", "--demo", "nvme", "--trace", stem],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if result.returncode != 0:
        print(result.stdout)
        print(result.stderr)
        return 1
    path = Path(stem + ".vcd")
    clock_id = cycles_id = None
    clock_time = cycles_time = None
    now = 0
    with path.open() as source:
        for raw in source:
            line = raw.strip()
            if line.startswith("$var"):
                fields = line.split()
                if len(fields) >= 5:
                    if fields[4] == "fabric_clock":
                        clock_id = fields[3]
                    elif fields[4] == "fabric_cycles":
                        cycles_id = fields[3]
            elif line.startswith("#"):
                now = int(line[1:])
            elif clock_id and line == "1" + clock_id and clock_time is None:
                clock_time = now
            elif cycles_id and line.startswith("b") and line.split()[-1] == cycles_id and cycles_time is None:
                value = line[1:line.index(" ")]
                if set(value) <= {"0", "1"} and int(value or "0", 2) != 0:
                    cycles_time = now
            if clock_time is not None and cycles_time is not None:
                break
    if clock_time is None or cycles_time is None:
        print("FAIL: VCD does not contain fabric_clock/fabric_cycles transitions", file=sys.stderr)
        return 1
    if clock_time != 5_000_000:
        print(f"FAIL: fabric_clock first posedge at {clock_time} ps, expected 5000000 ps", file=sys.stderr)
        return 1
    if cycles_time != clock_time:
        print(f"FAIL: fabric_cycles first update at {cycles_time} ps, expected {clock_time} ps", file=sys.stderr)
        return 1
    print(f"PASS multiclock VCD: fabric_clock and fabric_cycles commit at {clock_time} ps")
    path.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())