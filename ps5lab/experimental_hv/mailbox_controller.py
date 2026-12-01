"""Bounded, opt-in QEMU execution of the authored mailbox sequence."""
from dataclasses import asdict
import shutil
import struct

from ..harness import new_run, sha256, write_json
from ..vmmcall_observer import cpu_observation
from .controller import build, memory_contract
from .dispatcher import Dispatcher
from .execution import Execution
from .mailbox import MAILBOX, MailboxState
from .services import laboratory_registry
from .state import GuestState


CASES = {'completion': 0, 'timeout-rollback-retry': 1, 'rejections': 2, 'descriptor-mutation': 3}
TMR_CASES = {'tmr-completion': 0, 'tmr-rollback': 1, 'tmr-rejections': 2, 'tmr-sequential': 3}
MAX_CALLS = 7


def run(qemu, name, *, enabled=False, tmr=False):
    cases = TMR_CASES if tmr else CASES
    case = dict(name='mailbox-'+name, mailbox_case=cases[name], enabled=enabled,
                selector=MAILBOX, abi=1, address=0, length=0, value=0)
    if tmr:
        case['tmr_lab'] = True
    build_dir, manifest = build(case)
    run_dir = new_run('experimental-hv-mailbox-'+name)
    for filename in ('kernel.bin', 'loader.bin', 'build.json', 'layout.inc', 'lab-service-dispatch.inc'):
        shutil.copy2(build_dir/filename, run_dir/filename)
    report = dict(schema='experimental-hv-tmr-v1' if tmr else 'experimental-hv-mailbox-v1', name=name, run_dir=str(run_dir),
                  manifest=manifest, qemu_sha256=sha256(qemu), passed=False, calls=[], segments=[],
                  sony_bytes_loaded=False, sony_service_implemented=False, native_instruction_credit=0,
                  backend='QEMU TCG emulated SVM, single-vCPU authored host and guest',
                  ownership=[asdict(region) for region in (tmr_memory() if tmr else memory_contract()).regions])
    execution = None
    if tmr:
        from .tmr import contract
        report['tmr_contract']=contract()
    try:
        execution = Execution(qemu, run_dir, manifest)
        with execution:
            execute(execution, report, enabled)
            execution.session.qmp('quit')
            execution.session.proc.wait(timeout=3)
        write_json(run_dir/'report.json', report)
        if tmr:
            from .tmr_verify import verify_tmr_capture
            report['verification'] = verify_tmr_capture(run_dir)
        else:
            from .mailbox_verify import verify_mailbox_capture
            report['verification'] = verify_mailbox_capture(run_dir)
        report['passed'] = True
    except Exception as exc:
        report['error'] = f'{type(exc).__name__}: {exc}'
        if execution is not None:
            report.update(steps=execution.steps, snapshots=execution.snapshots)
    write_json(run_dir/'report.json', report)
    return report


def execute(execution, report, enabled):
    labels = execution.manifest['labels']
    for key in ('call_site', 'vmexit_observation', 'ud_handler'):
        execution.breakpoint(labels[key])
    before = execution.advance()
    if before['rip'] != labels['call_site']:
        raise ValueError('Guest did not reach the authored call site')
    execution.breakpoint(labels['call_site'], False)

    def segment(state, targets, first, last):
        after = execution.run_until(state, targets | {labels['rejected']}, last, budget=256)
        execution.snapshot(last)
        report['segments'].append(dict(phase=last, first=first, last=last, before=state, after=after))
        if after['rip'] == labels['rejected']:
            raise ValueError(f'Authored fixture rejected {last}')
        return after

    tmr = report['manifest']['case'].get('tmr_lab', False)
    for index in range(12 if tmr else MAX_CALLS):
        base = f'call{index}'
        execution.snapshot(base+'_before')
        observation = cpu_observation(execution.remote, execution.session, before,
            origin='independent-authored-guest', virtualization=dict(cpuid_svm=True, nested_guest=True,
                vmmcall_intercept=enabled, accelerator='tcg'))
        after = execution.advance()
        observation['instruction_attempted'] = True
        execution.snapshot(base+'_exit')
        entry = dict(observation=observation, after_call=after)
        report['calls'].append(entry)
        if not enabled:
            if after['rip'] != labels['ud_handler']:
                raise ValueError('Disabled profile did not deliver architectural #UD')
            entry['fault_frame_hex'] = execution.remote.memory(after['rsp'], 40).hex()
            break
        vmcb = (execution.run/f'{base}_exit-vmcb.bin').read_bytes()
        reason = struct.unpack_from('<Q', vmcb, 0x70)[0]
        if after['rip'] != labels['vmexit_observation'] or reason != 0x81:
            raise ValueError('Expected a real VMMCALL VMEXIT')
        payload = (execution.run/f'{base}_before-payload.bin').read_bytes()
        snapshot = (execution.run/f'{base}_before-mailbox.bin').read_bytes()
        reader = lambda address, size: payload[address-0x70000:address-0x70000+size]
        if tmr:
            from .tmr import TmrState
            mailbox = TmrState.from_snapshot(snapshot)
            memory = tmr_memory(reader)
        else:
            mailbox = MailboxState.from_snapshot(snapshot)
            memory = memory_contract(reader)
        state = GuestState(before, reason, bytes.fromhex(observation['instruction']['bytes_hex']), labels['call_site'])
        result = Dispatcher(laboratory_registry(mailbox=mailbox), enabled=True).dispatch(state, memory)
        entry['planned_result'] = asdict(result)
        segment(after, {labels['response_ready']}, base+'_exit', base+'_dispatch')
        execution.breakpoint(labels['return_aftercall'])
        resumed = execution.advance()
        execution.breakpoint(labels['return_aftercall'], False)
        if resumed != state.apply(result):
            raise ValueError(f'VMRUN result differs from the service oracle at {base}')
        entry['resumed_state'] = resumed
        execution.snapshot(base+'_resumed')
        after = segment(resumed, {labels['call_site'], labels['guest_finished']}, base+'_resumed', base+'_next')
        if after['rip'] == labels['guest_finished']:
            break
        before = after
    else:
        raise ValueError('Guest exceeded the mailbox call budget')
    report.update(final_registers=after, steps=execution.steps, snapshots=execution.snapshots,
                  memory_differences=execution.differences(), verified_authored_steps=len(execution.steps))


def tmr_memory(reader=None):
    from .tmr import memory_contract as contract
    return contract(reader)
