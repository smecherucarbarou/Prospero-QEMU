"""Compact one-instruction-TB execution counter, cross-checked with RSP traces."""
import re


def compare_prefix_trace(trace, reference, frontier):
    pcs=[int(pc,16) for pc in re.findall(r'^Trace \d+: [^\r\n]*\[[0-9a-f]+/([0-9a-f]+)/',trace,re.M|re.I)]
    if pcs and pcs[-1]==frontier:pcs.pop()  # Breakpoint TB did not retire its instruction.
    if not pcs:raise ValueError('No passive execution records')
    rep={s['rip'] for s in reference if s['mnemonic'].startswith('rep ')}
    sequential={s['rip'] for s in reference if not s['mnemonic'].startswith(('rep ','j','loop'))
                and s['mnemonic'] not in ('call','ret','retfq','iretq')}
    # QEMU may log a TB entry that exits before its first instruction. A
    # recorded non-self branch/call can likewise reenter before retirement.
    # This is an inferred counter; full endpoint/memory checks remain mandatory.
    nonself={s['rip'] for s in reference if s.get('after',{}).get('rip') is not None
             and s['after']['rip']!=s['rip']}
    self_targets={s['rip'] for s in reference if s.get('after',{}).get('rip')==s['rip']}
    sequential|=nonself-self_targets
    def normalized(items):
        result=[]
        for pc in items:
            if result and result[-1]==pc and pc in rep|sequential:continue
            result.append(pc)
        return result
    actual=normalized(pcs);expected=normalized([s['rip'] for s in reference])
    if actual!=expected:
        first=next((n for n,(a,b) in enumerate(zip(actual,expected)) if a!=b),min(len(actual),len(expected)))
        raise ValueError(f'Passive execution differs from short verified trace at {first}; lengths {len(actual)}/{len(expected)}')
    return dict(cross_checked_original_instruction_count=len(actual),raw_tb_events=len(pcs),
                repeated_tb_events_collapsed=len(pcs)-len(actual),
                ordered_original_rips_match_independently_verified_short_trace=True,
                method='Inferred from QEMU exec,nochain; one-insn-per-tb; sequential TB reentries and REP iterations collapsed; exact reference path checked',
                independently_verified_register_effects_per_instruction=False)
