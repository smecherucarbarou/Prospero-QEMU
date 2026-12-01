"""Exact-site 1F enable operation for the measured QEMU identity provider.

No Sony feature masks are claimed. No guest pointer arguments are invented.
"""
import json
from types import SimpleNamespace
from .services import Registry,ServiceSpec
from .state import Result,Outcome
from ..x86_effects import Dependency

SITE=0xffffffff80dc22c9
RETURN=0xffffffff80bcaae4
ACTIVE='x-ps5lab-cpuid-masquerade-active'
POLICY='x-ps5lab-cpuid-personality'
QUERIES='x-ps5lab-cpuid-queries'
LEAVES=(0,1,0x80000000,0x80000002,0x80000003,0x80000004)


def validate_policy(policy,system):
    if policy.get('policy')!='measured-qemu-identity-v1' or len(policy.get('rows',[]))!=6:
        raise Dependency('sony-cpuid-unknown-personality')
    for leaf,row in zip(LEAVES,policy['rows']):
        if not isinstance(row,list) or len(row)!=5 or row[0]!=leaf or any(type(v) is not int or not 0<=v<=0xffffffff for v in row):
            raise Dependency('sony-cpuid-invalid-personality-row')
        expected=system['_cpuid'][(leaf,0)]
        if (row[1]!=expected[0] if leaf==1 else row[1:]!=list(expected)):
            raise Dependency('sony-cpuid-personality-differs-from-measurement',leaf=leaf)


def qmp_read(session,path,prop):
    value=session.qmp('qom-get',dict(path=path,property=prop))
    return dict(property=prop,value=value,event_index=len(session.events)-1)


def validate_event(event,memory,system,qmp):
    before=event['before'];after=event['after'];detail=event['detail'];reads=detail['reads']
    assert event['mode']=='experimental-sony-cpuid-hle' and before['rip']==SITE and before['rax']==31 and not before['cs']&3
    assert before['rbp']==before['rsp'] and int.from_bytes(memory.read(before['rsp']+8,8),'little')==RETURN
    assert after==dict(before,rax=0,rip=SITE+3)
    assert not event['vmexit_observed'] and event['native_instruction_credit']==0 and event['guest_memory_writes']==[]
    assert [x['property'] for x in reads]==['x-ps5lab-cpuid-masquerade',ACTIVE,ACTIVE,POLICY,QUERIES]
    assert [reads[n]['value'] for n in (0,1,2,4)]==[True,False,True,0]
    assert [x['event_index'] for x in reads]==sorted(x['event_index'] for x in reads)
    for x in reads:assert qmp[x['event_index']]=={'return':x['value']}
    assert qmp[detail['set_event_index']]=={'return':{}}
    assert reads[1]['event_index']<detail['set_event_index']<reads[2]['event_index']
    validate_policy(json.loads(reads[3]['value']),system)


class SonyCpuidHle:
    def __init__(self):
        self.enabled=False;self.cpu_path=None;self.events=[]
        self.registry=Registry(sony_cpuid=True)
        self.registry.register(ServiceSpec(31,'enable-measured-cpuid-personality',('rax',),('rax',),
            'read verified wrapper stack only','enable actual QEMU CPU identity mediation',
            'exact Sony boot caller; paused single AMD17 CPU; matching measured identity',
            'backend active with matching identity before EAX=0',(), 'rsp-sony-cpuid',
            namespace='experimental-sony-cpuid',evidence='Original failure string and three no-argument call sites; masks experimental'),self.dispatch)

    def dispatch(self,state,memory):
        if not self.enabled or state.registers['rax']!=31 or state.registers.get('rip')!=SITE or state.registers.get('cs',3)&3:
            raise Dependency('sony-cpuid-provider-not-established')
        return Result(Outcome.HANDLED,0)

    def apply(self,remote,session,before,insn,memory,system):
        if before['rip']!=SITE:return None
        if insn.bytes.hex()!='0f01d9' or before['rax']!=31 or before['cs']&3 or before['rbp']!=before['rsp']:
            raise Dependency('sony-cpuid-site-mismatch')
        from ..native_cr3_lab import check_access
        memory.check(before['rsp'],16);check_access(memory,before,before['rsp'],16,'read')
        raw=remote.memory(before['rsp'],16)
        if raw!=memory.read(before['rsp'],16) or int.from_bytes(raw[8:],'little')!=RETURN:
            raise Dependency('sony-cpuid-unverified-caller')
        cpus=session.qmp('query-cpus-fast')
        if len(cpus)!=1 or cpus[0]['cpu-index']!=0:raise Dependency('sony-cpuid-single-cpu-only')
        path=cpus[0]['qom-path'];reads=[qmp_read(session,path,'x-ps5lab-cpuid-masquerade'),qmp_read(session,path,ACTIVE)]
        if reads[0]['value'] is not True or reads[1]['value'] is not False:
            raise Dependency('sony-cpuid-provider-not-armed')
        session.qmp('qom-set',dict(path=path,property=ACTIVE,value=True));set_index=len(session.events)-1
        try:
            reads += [qmp_read(session,path,p) for p in (ACTIVE,POLICY,QUERIES)]
            if reads[2]['value'] is not True or reads[4]['value']!=0:raise Dependency('sony-cpuid-enable-readback')
            validate_policy(json.loads(reads[3]['value']),system)
        except Exception:
            session.qmp('qom-set',dict(path=path,property=ACTIVE,value=False));raise
        self.enabled=True;self.cpu_path=path
        result=self.registry.bindings[31][1](SimpleNamespace(registers=before),memory)
        after=dict(before,rax=result.status,rip=SITE+3)
        packet=bytearray.fromhex(remote.command('g'))
        for name,index in (('rax',0),('rip',16)):packet[index*8:index*8+8]=after[name].to_bytes(8,'little')
        if remote.command('G'+packet.hex())!='OK' or remote.architectural_registers()!=after:
            raise RuntimeError('CPUID HLE altered undeclared guest state')
        self.events.append(dict(mode='experimental-sony-cpuid-hle',before=before,after=after,
            detail=dict(cpu_path=path,reads=reads,set_event_index=set_index,policy='measured-qemu-identity-v1',authentic_sony_masks=False),
            vmexit_observed=False,native_instruction_credit=0,guest_memory_writes=[]))
        return after
