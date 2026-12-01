"""Summarize QEMU diagnostics without treating log silence as success."""
from collections import Counter
import re


def analyze_trace(text):
    vectors = Counter(re.findall(r"Servicing hardware INT=0x([0-9a-fA-F]+)", text))
    faults = [line for line in text.splitlines() if "check_exception old:" in line or "Triple fault" in line]
    errors = [line for line in text.splitlines()
              if any(term in line.lower() for term in
                     ("titania:", "ps5lab-irq:", "invalid read", "invalid write", "unimplemented", "unassigned"))]
    return {"scope": "entire synthetic VM run, including firmware",
            "hardware_interrupt_vectors": dict(vectors),
            "exception_transition_count": len(faults), "exception_lines_first_40": faults[:40],
            "device_diagnostic_count": len(errors), "device_diagnostics_first_100": errors[:100],
            "triple_fault": "Triple fault" in text}
