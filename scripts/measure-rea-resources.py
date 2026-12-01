"""Run inside WSL while the locally tested REA MCP owns its Ghidra JVM."""
import json
import os
from pathlib import Path

measurements=[]
for process in Path('/proc').iterdir():
    if not process.name.isdecimal():continue
    try:
        arguments=(process/'cmdline').read_bytes().decode().split('\0')
        if not arguments[0].endswith('/java') or not any('ReaGhidraBridge' in arg for arg in arguments):continue
        status=dict(line.split(':',1) for line in (process/'status').read_text().splitlines() if ':' in line)
        flags=[a for a in arguments if a.startswith(('-Xmx','-XX:ParallelGCThreads','-XX:CICompilerCount'))]
        row=dict(pid=int(process.name),resource_flags=flags,
                 cpus_allowed=status['Cpus_allowed_list'].strip(),rss=status['VmRSS'].strip())
        assert '-Xmx1024M' in flags and len(os.sched_getaffinity(row['pid']))==2
        measurements.append(row)
    except (FileNotFoundError,PermissionError,ProcessLookupError):continue
assert measurements, 'Owned REA Ghidra JVM not found'
Path(os.environ.get('PS5LAB_REPO_WSL', '.'), 'evidence/globe700-rea/resources.json').write_text(json.dumps(measurements,indent=2))
print(json.dumps(measurements))
