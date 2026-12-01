"""Prepare guest-specific loader metadata and simulate only its effect-check path."""
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.globe_preload_probe import prepare
if __name__=='__main__':
    h=prepare()[4]
    print(json.dumps(dict(modeled_count=h['modeled_instruction_count'],stop=h['modeled_stop'],
        module_va=hex(h['plan']['module_va']),module_pa=hex(h['plan']['module_page']),
        quarantine=[hex(h['plan']['quarantine_va_start']),hex(h['plan']['quarantine_va_end'])],
        stack_bytes=h['plan']['stack_bytes'],efi_descriptors=len(h['plan']['efi_descriptors'])),indent=2))
