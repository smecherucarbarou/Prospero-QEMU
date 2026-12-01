"""Offline synthetic arithmetic path only; this is never retirement evidence."""
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json
from ps5lab.globe_preload_probe import prepare,memory_factory,system_context
from ps5lab.globe_handoff_probe import decoder,instruction
from ps5lab.x86_effects import predict,Dependency

def main():
    out=ROOT/'evidence/globe700-sony-msr'
    prepared=prepare(profiles=ROOT/'evidence/globe700-lbr/profiles',qemu=ROOT/'build/globe-lbr/qemu-system-x86_64.exe',output=out/'offline-preflight')
    _,_,_,_,h,c,data=prepared
    state=dict(json.loads((ROOT/'evidence/globe700-prefix/report.json').read_text())['entry_registers'])
    state['rsp']=h['plan']['stack_top'];memory=memory_factory(c,data,h['words'],h['plan'])
    context=system_context();context.update(_sony_msr_experiment=True,_sony_shadow={i:0 for i in range(0xc000010f,0xc0000118)})
    md=decoder();trace=[]
    for _ in range(50000):
        i=instruction(md,memory.loads,data,state['rip'])
        try:effect=predict(i,state,memory.read,system_state=context)
        except Dependency as error:
            stop=dict(rip=state['rip'],**error.detail);break
        for w in effect['writes']:
            memory.check(w['address'],len(bytes.fromhex(w['bytes_hex'])),True)
            memory.write(w['address'],bytes.fromhex(w['bytes_hex']))
        for x in effect.get('system_effects',[]):
            if x['kind'] in ('gdt','idt'):context[x['kind']+'_base']=x['base'];context[x['kind']+'_limit']=x['limit']
            if x['kind']=='synthetic-sony-msr':context['_sony_shadow'][x['msr']]=x['value']
            if x['kind']=='architectural-msr':context.setdefault('_architectural_msr',{})[x['msr']]=x['value']
        trace.append(dict(rip=i.address,bytes_hex=i.bytes.hex(),mnemonic=i.mnemonic));state=effect['after']
    else:stop=dict(reason='model-budget')
    report=dict(execution_evidence=False,steps=len(trace),tail=trace[-16:],stop=stop)
    write_json(out/'offline-synthetic-path.json',report);print(json.dumps(report))

if __name__=='__main__':main()
