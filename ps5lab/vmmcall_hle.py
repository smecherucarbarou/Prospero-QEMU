"""Strict synthetic HLE policy. Responses are admitted only in authored guests."""
import copy
import json
from pathlib import Path

from .harness import ROOT,write_json

PROFILE=ROOT/'configs/vmmcall-hle-lab.json'
SONY_SITE=0xffffffff80dc24df
SONY_WRAPPER=0xffffffff80dc24d0
OUTCOMES=('unsupported-service','synthetic-success','synthetic-error')


def load_profile(path=PROFILE,*,opt_in=False):
    config=json.loads(Path(path).read_text())
    if config['name']!='vmmcall-hle-lab' or config['classification']!='synthetic-research-only':
        raise ValueError('Explicit synthetic HLE classification required')
    if config['backend']!='authored-svm-guest-only' or config['enabled'] is not False:
        raise ValueError('Profile must default OFF and remain restricted to authored guests')
    if config['sony']!=dict(rip=SONY_SITE,selector=0x14,opcode_hex='0f01d9',calling_function=SONY_WRAPPER,policy='retain-real-stop'):
        raise ValueError('Unexpected native stop policy')
    synthetic=config['synthetic']
    if (synthetic['call_site_label']!='call_site' or synthetic['responses']!=list(OUTCOMES)
            or synthetic['selector']!=0x14 or synthetic['suboperation']!=1
            or synthetic['buffer_physical']!=0x70000 or synthetic['buffer_bytes']!=0x10000
            or synthetic['error_code']!=22):
        raise ValueError('Unknown authored synthetic contract')
    result=copy.deepcopy(config);result['enabled']=bool(opt_in)
    return result


def classify(config,observation,*,origin,call_site=None,response='unsupported-service'):
    """Pure admission/response classification; never writes CPU or RAM."""
    if config is None or config.get('enabled') is not True:return None
    if response not in OUTCOMES:raise ValueError('Unknown synthetic response')
    if origin not in ('original-Sony-Globe-7.00','independent-authored-guest'):
        raise ValueError('Unknown HLE execution origin')
    native=origin=='original-Sony-Globe-7.00'
    if native and response!='unsupported-service':raise ValueError('Synthetic returns prohibited for original Sony execution')
    expected=config['sony']['rip'] if native else call_site
    state=observation['registers'];instruction=observation['instruction']
    if expected is None or instruction!={'rip':expected,'bytes_hex':'0f01d9'} or state['rip']!=expected:
        raise ValueError('HLE call-site/opcode mismatch')
    if state['rax']!=0x14 or state['cs']&3:raise ValueError('HLE selector/CPL mismatch')
    if not native:
        s=config['synthetic']
        if (state['rbx'],state['rcx'],state['rdx'])!=(s['suboperation'],s['buffer_physical'],s['buffer_bytes']):
            raise ValueError('HLE authored argument range mismatch')
    return dict(schema='vmmcall-hle-decision-v1',profile=config['name'],enabled=True,
        origin=origin,classification='synthetic-research-only',response=response,
        action='retain-real-stop' if native else 'stop-unsupported' if response==OUTCOMES[0] else 'authored-vmcb-return-only',
        return_rax=None if native or response==OUTCOMES[0] else 0 if response==OUTCOMES[1] else config['synthetic']['error_code'],
        authenticated_service=False,tmr_mapping_completed=False,psp_authorization_created=False,
        native_retirement_credit=0,synthetic_counts_must_remain_separate=True,
        side_effect_contract='No ownership, security, PSP, second-stage or IOMMU effects are supplied')


def observe_sony(config,observation,steps,run):
    decision=classify(config,observation,origin='original-Sony-Globe-7.00')
    if decision is None:return None
    if not any(s['rip']==SONY_WRAPPER and s['bytes_hex']=='55' for s in steps):
        raise ValueError('Original calling function was not observed')
    evidence=dict(schema='vmmcall-hle-native-observation-v1',decision=decision,
        calling_function=SONY_WRAPPER,observation=observation,
        subsequent_dependencies=dict(actual_continuation_executed=False,
            expected_return=observation['return_path'],
            unknown=['Hypervisor ownership and page-table effects','PSP mailbox descriptor submission/completion']),
        original_instruction_attempted=False,synthetic_response_applied=False)
    write_json(Path(run)/'vmmcall-hle-observation.json',evidence)
    return evidence
