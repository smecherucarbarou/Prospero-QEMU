"""Finalize existing captures only: this command never launches QEMU."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.artifacts import export_artifacts

if __name__ == '__main__':
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('stage', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--compact', action='store_true', help='Export large JSON as gzip without a second raw copy')
    args = parser.parse_args()
    result = export_artifacts(args.stage, args.output, compact=args.compact)
    print(json.dumps(result, indent=2), flush=True)
