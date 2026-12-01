"""Compare exact native QEMU deadline events with scalar BIOS execution."""
import importlib.util
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json
from ps5lab.checkpoint import save_checkpoint,load_checkpoint

spec=importlib.util.spec_from_file_location('budget_fixture',ROOT/'scripts/test-native-device-checkpoint.py')
fixture=importlib.util.module_from_spec(spec);spec.loader.exec_module(fixture)

if __name__=='__main__':
    output=ROOT/'runs/native-budget-calibration-01';output.mkdir(exist_ok=False)
    binary=json.loads((ROOT/'evidence/native-forward/build.json').read_text())['binary']
    source,remote,conn=fixture.launch(binary,output/'source')
    try:receipt=save_checkpoint(source,remote,output/'start.vmstate')
    finally:source.close();conn.close()
    scalar,remote,conn=fixture.launch(binary,output/'scalar',True)
    try:
        load_checkpoint(scalar,remote,receipt);start=scalar.qmp('query-replay')['icount']
        for _ in range(64):assert remote.command('s').startswith(('S05','T05'))
        expected=remote.architectural_registers();delta=scalar.qmp('query-replay')['icount']-start
        assert delta==64
    finally:scalar.close();conn.close()
    native,remote,conn=fixture.launch(binary,output/'native',True)
    try:
        load_checkpoint(native,remote,receipt);start=native.qmp('query-replay')['icount']
        native.qmp('qom-set',dict(path='/machine/peripheral/native-budget',property='events',value=64))
        stop=remote.command('c');actual=remote.architectural_registers()
        delta=native.qmp('query-replay')['icount']-start
        assert stop.startswith(('S05','T05')) and delta==64 and actual==expected,(delta,actual,expected)
        assert native.qmp('qom-get',dict(path='/machine/peripheral/native-budget',property='expired'))
        result=dict(passed=True,native_events=delta,all_core_registers_match_scalar=True,sony_instructions_executed=0)
        write_json(ROOT/'evidence/native-forward/native-budget-calibration.json',result)
        print(json.dumps(result),flush=True)
    finally:native.close();conn.close()
