"""Extract existing native batch receipts without reading an entire report."""
import argparse
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.capture_stream import find_steps
from ps5lab.harness import write_json

if __name__=='__main__':
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('report',type=Path);parser.add_argument('output',type=Path)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    for index,record in enumerate(find_steps(args.report,b'"kind": "vm-free-pages"')):
        write_json(args.output/f'vm-free-batch-{index}.json',record)
        print(f"Captured batch {index}: rbx={record['before']['rbx']:#x}, r15={record['before']['r15']:#x}, events={record['instrumented_instruction_events']}",flush=True)
