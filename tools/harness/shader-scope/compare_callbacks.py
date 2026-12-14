"""Compare the commands around one override in two debug logs."""
import argparse
import difflib
from pathlib import Path


def callback(path, section, occurrence, phase):
    start = f"3DMigoto {phase} {{"
    target = f"[{section}]".casefold()
    commands = []
    with path.open(encoding="utf-8", errors="replace") as log:
        for number, line in enumerate(log, 1):
            line = line.rstrip()
            if line == start:
                commands = [line]
                first = number
            elif commands and line == "3DMigoto }":
                if any(target in command.casefold() for command in commands):
                    occurrence -= 1
                    if not occurrence:
                        return f"{path} (line {first})", commands
                commands = []
            elif commands and line.startswith("3DMigoto  "):
                commands.append(line.removeprefix("3DMigoto "))
    raise ValueError(f"{path} lacks the requested complete {phase} callback for [{section}]")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("section", help="full INI section name without brackets")
    parser.add_argument("--occurrence", type=int, default=1)
    parser.add_argument("--phase", choices=("pre", "post"), default="pre")
    args = parser.parse_args()
    if args.occurrence < 1:
        parser.error("--occurrence must be positive")
    try:
        (left, before), (right, after) = (
            callback(path, args.section, args.occurrence, args.phase)
            for path in (args.reference, args.candidate)
        )
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if before == after:
        print(f"Matching {args.phase} callback for [{args.section}]")
        return 0
    for line in difflib.unified_diff(before, after, left, right, lineterm=""):
        print(line)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
