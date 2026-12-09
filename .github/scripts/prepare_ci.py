"""Use the same SDK checkout selected for this provider build."""

import argparse
from pathlib import Path
import runpy
import sys


def main(arguments=None):
    arguments = list(sys.argv[1:] if arguments is None else arguments)
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--workspace", type=Path, required=True)
    selected, _ = parser.parse_known_args(arguments)
    module = (selected.workspace.resolve(strict=True) / "sdk-owner" / "sdk" /
              "logonomic_cli_addon_sdk" / "cmake" / "prepare_observation_ci.py")
    if not module.is_file():
        raise RuntimeError(f"The selected SDK preparation module is missing: {module}")
    runpy.run_path(str(module))["main"]('codex', arguments)


if __name__ == "__main__":
    main()
