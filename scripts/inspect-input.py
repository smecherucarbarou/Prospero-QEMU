"""Hash explicitly supplied local inputs. Never downloads or executes them."""
import argparse
import hashlib
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("input", type=Path)
args = parser.parse_args()
path = args.input.resolve(strict=True)
with path.open("rb") as stream:
    digest = hashlib.file_digest(stream, "sha256").hexdigest()
print(json.dumps({"path": str(path), "bytes": path.stat().st_size,
                  "sha256": digest, "executed": False}, indent=2))
