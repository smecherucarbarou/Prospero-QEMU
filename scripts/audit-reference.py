from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.audit import audit_reference

if __name__ == "__main__":
    audit_reference()
