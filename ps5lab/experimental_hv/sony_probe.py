"""Observation-only bridge; original Sony state never enters the lab execution ABI."""
from .dispatcher import Dispatcher
from .services import laboratory_registry

RIP=0xffffffff80dc24df
SELECTOR=0x14


def compare_tmr_contract(obs,memory):
    """Attach existing TMR policy to verified Sony evidence, without dispatch."""
    from dataclasses import asdict
    from ..early_paging import inventory,PhysicalCapture
    from ..native_cr3_lab import physical_regions
    from .tmr import contract,TmrState,TmrPhase
    bridge=inspect_observation(obs)
    r=obs['registers'];start=r['rcx'];length=r['rdx'];end=start+length
    policy=contract()
    # Census only. Guest control registers stay intact and accesses were already
    # checked by the Sony observer with its supervisor permission model.
    structural=dict(r,cr4=r['cr4']&~((1<<20)|(1<<21)))
    census=inventory(PhysicalCapture(physical_regions(memory)).read,structural,40)
    active=[pa for pa in census['table_pages'] if start<pa+4096 and pa<end]
    allocation=next((item for item in policy['allocations'] if item['identifier']==r['rbx']),None)
    availability=Dispatcher(laboratory_registry(mailbox=TmrState())).inspect_selector(r['rax'])
    required_owner=policy['required_owner']
    checks=dict(identifier_supported=allocation is not None,
                aligned=(start|length)&(policy['alignment']-1)==0,
                bounded_length=0<length<=policy['maximum_interval'],
                matches_lab_allocation=allocation is not None and
                    (start,length)==(allocation['start'],allocation['length']),
                complete_recorded_backing=bridge['ownership']['complete'],
                lab_owner=bridge['ownership']['complete'] and
                    all(x['owner']==required_owner for x in bridge['ownership']['recorded_backing']),
                disjoint_from_active_tables=not active,
                native_svm_exit_observed=bridge['architecture']['vmexit_observed'],
                efer_svme=bridge['architecture']['efer_svme'],
                selector_registered=availability['registered'])
    regions=[dict(start=max(start,x['pa']),end=min(end,x['pa']+x['size']),owner=x['owner'])
             for x in memory.pmap_regions if x['pa']<end and start<x['pa']+x['size']]
    if regions!=bridge['ownership']['recorded_backing']:
        raise ValueError('Sony bridge ownership differs from the live memory manager')
    descriptor=bridge['descriptor_dependency']
    return dict(schema='sony-tmr-contract-comparison-v1',policy=policy,
                original_registers=dict(r),original_instruction=obs['instruction'],
                selector_discovery=availability,checks=checks,
                active_table_pages_in_request=active,
                observed_allocations=regions,
                unassigned_padding=bridge['ownership']['unowned_intervals_not_read'],
                transaction_sidecar=dict(before=asdict(TmrState()),
                    after=asdict(TmrState(phase=TmrPhase.UNSUPPORTED_PLATFORM_OPERATION)),
                    scope='Host evidence only; no guest ledger or allocation ownership change'),
                descriptor_lifecycle=dict(address=descriptor['future_va'],initialized=False,
                    validated=False,submitted=False,current_bytes_hex=descriptor['current_bytes_hex']),
                mailbox_lifecycle=dict(command=0x75,submitted=False,completion_observed=False,
                    descriptor_status_observed=False),
                unsupported_effects=bridge['missing'],
                dispatch_performed=False,guest_writes=[],register_changes={},
                resume_authorized=False,native_retirement_credit=0)


def inspect_observation(obs):
    r=obs['registers']
    if (obs['origin']!='original-Sony-Globe-7.00' or r['rip']!=RIP or r['rax']!=SELECTOR
            or obs['instruction']!=dict(rip=RIP,bytes_hex='0f01d9') or obs['cpl']!=0
            or obs['controls']['cr3']!=r['cr3'] or obs['instruction_attempted'] or obs['retired']):
        raise ValueError('Sony integration call-site/state mismatch')
    availability=Dispatcher(laboratory_registry()).inspect_selector(SELECTOR)
    if availability['registered']:raise ValueError('Unexpected Sony service registration')
    argument=obs['argument_memory'];start=r['rcx'];end=start+r['rdx']
    if not 0<=start<end<=1<<64 or (argument['numeric_start'],argument['numeric_length'],argument['numeric_end'])!=(start,r['rdx'],end):
        raise ValueError('Argument interval mismatch')
    cursor=start;ownership=[]
    intervals=[(x['start'],x['end'],x) for x in argument['owned_physical_intersections']]
    intervals += [(x['start'],x['end'],None) for x in argument['unowned_intervals_not_read']]
    for a,b,item in sorted(intervals,key=lambda x:x[:2]):
        if a!=cursor or not a<b<=end:raise ValueError('Ownership coverage overlaps or has unreported gaps')
        if item:
            owner=item['owner']
            if not owner['pa']<=a<b<=owner['pa']+owner['size'] or not owner.get('owner'):
                raise ValueError('Ownership intersection escapes recorded backing')
            ownership.append(dict(start=a,end=b,owner=owner['owner']))
        cursor=b
    if cursor!=end:raise ValueError('Incomplete ownership accounting')
    frames=obs['frame_chain']
    if not frames or not frames[0].get('reliable') or frames[0]['verified_call_rip']!=0xffffffff8050b615 or frames[0]['return_rip']!=0xffffffff8050b61a:
        raise ValueError('Native caller frame is not independently supported')
    pointer=(frames[0]['parent_frame']-0x50)&~31
    stack=next(x for x in obs['referenced_kernel_memory'] if x['role']=='current verified kernel stack')
    raw=bytes.fromhex(stack['bytes_hex']);offset=pointer-stack['va']
    if not stack['walk']['allowed'] or not 0<=offset<=len(raw)-32:raise ValueError('Future descriptor storage is outside verified stack snapshot')
    return dict(schema='sony-hv-integration-probe-v1',mode='read-only; retain original stop',
        instruction=obs['instruction'],registers=dict(r),controls=obs['controls'],calling_function='psp_mbox_map_tmr',
        selector_availability=availability,platform_service='unsupported',
        architecture=dict(efer_svme=bool(r['efer']&0x1000),expected_exception=obs['virtualization']['expected_architectural_exception'],
            instruction_attempted=False,vmexit_observed=False),
        arguments=dict(rbx=r['rbx'],rcx=r['rcx'],rdx=r['rdx'],interpretation='Candidate address/length; no authenticated address-space contract'),
        ownership=dict(recorded_backing=ownership,unowned_intervals_not_read=argument['unowned_intervals_not_read'],
            complete=not argument['unowned_intervals_not_read'],lab_guest_ownership_granted=False,access_authorized=False),
        descriptor_dependency=dict(future_va=pointer,current_bytes_hex=raw[offset:offset+32].hex(),
            initialized=False,submitted=False,source='Reliable caller RBP; align_down(RBP-0x50,32); verified stack bytes',
            sequence='0x14 must first return zero, then descriptor initialization, command 0x75 and result checks; failure calls 0x15',
            contract_reference='evidence/experimental-hv-descriptor/rea/descriptor-contract.json'),
        reusable=['VMMCALL observer and verified memory snapshots','HV registry/dispatcher availability query','Explicit lab state/memory/result abstractions for a future separately validated backend'],
        missing=['Authentic 0x14/0x15 inputs, outputs and memory side effects','PSP command 0x75 and descriptor completion semantics',
            'Platform ownership, NPT/IOMMU, cache/synchronization and authorization contract','Native SVM host/intercept/resume environment; none supplied here'],
        response_applied=False,rip_modified=False,native_retirement_credit=0)
