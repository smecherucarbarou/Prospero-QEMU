"""Verify the actual Windows Codex -> WSL stdio registration, locally."""
import json
from pathlib import Path
import queue
import subprocess
import threading
import tomllib
import os as _os
ANALYSIS = _os.environ.get('PS5LAB_ANALYSIS_DIR') or sys.exit('Set PS5LAB_ANALYSIS_DIR to your local analysis workspace (WSL path).')
REPO_WSL = _os.environ.get('PS5LAB_REPO_WSL') or sys.exit('Set PS5LAB_REPO_WSL to this repository path as seen from WSL.')

ROOT=Path(__file__).resolve().parents[1]
OUT=ROOT/'evidence/globe700-rea'


def main():
    config=tomllib.loads((Path.home()/'.codex/config.toml').read_text())['mcp_servers']['rea-globe700']
    replies=queue.Queue();counter=0
    with (OUT/'mcp-registered-stderr.log').open('w') as stderr:
        process=subprocess.Popen([config['command'],*config['args']],stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,stderr=stderr,text=True,encoding='utf-8')
        def receive():
            for line in process.stdout:
                try:replies.put(json.loads(line))
                except ValueError:replies.put(dict(non_json_stdout=line))
        threading.Thread(target=receive,daemon=True).start()
        def notify(method,params):
            process.stdin.write(json.dumps(dict(jsonrpc='2.0',method=method,params=params))+'\n');process.stdin.flush()
        def request(method,params):
            nonlocal counter
            counter+=1;process.stdin.write(json.dumps(dict(jsonrpc='2.0',id=counter,method=method,params=params))+'\n');process.stdin.flush()
            while True:
                reply=replies.get(timeout=150)
                if reply.get('id')==counter:
                    if 'error' in reply:raise RuntimeError(reply['error'])
                    return reply['result']
        try:
            initialized=request('initialize',dict(protocolVersion='2025-11-25',capabilities={},
                clientInfo=dict(name='ps5lab-registered-launcher-test',version='1')))
            notify('notifications/initialized',{})
            inventory=request('tools/list',{})
            (OUT/'mcp-registered-tools.json').write_text(json.dumps(inventory,indent=2))
            selected=[t for t in inventory['tools'] if t['name'] in
                ('open_binary','inspect_native_instruction','procedure_pseudo_code','close_binary','binary_session')]
            result=dict(passed=True,server=initialized['serverInfo'],tool_count=len(inventory['tools']),
                        selected_schemas={t['name']:t['inputSchema'] for t in selected},
                        exact_codex_registered_command_used=True,launched_target_elf=False)
            def call(name,arguments,filename):
                value=request('tools/call',dict(name=name,arguments=arguments))
                (OUT/filename).write_text(json.dumps(value,indent=2))
                assert not value.get('isError'), value
                return value
            call('open_binary',dict(path=ANALYSIS+'/input/globe700-ptload-analysis.elf',
                provider_id='ghidra'),'mcp-native-open.json')
            instruction=call('inspect_native_instruction',dict(address='0xffffffff808c483f'),'mcp-native-instruction.json')
            assert '488b00' in json.dumps(instruction)
            pseudocode=call('procedure_pseudo_code',dict(procedure='0xffffffff808c47f0'),'mcp-native-pseudocode.json')
            assert '0xffff80000009b6c4' in json.dumps(pseudocode)
            subprocess.run(['C:/Windows/System32/wsl.exe','-d','Ubuntu','--','python3',
                REPO_WSL+'/scripts/measure-rea-resources.py'],check=True,timeout=15)
            call('close_binary',{},'mcp-native-close.json')
            result.update(native_opcode_verified='488b00',native_pseudocode_verified=True,
                          native_provider='ghidra',analyzed_representation=True)
            (OUT/'mcp-registered-test.json').write_text(json.dumps(result,indent=2))
            print(json.dumps({k:v for k,v in result.items() if k!='selected_schemas'}))
        finally:
            process.stdin.close()
            try:process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                process.terminate();process.wait(timeout=10)


if __name__=='__main__':main()
