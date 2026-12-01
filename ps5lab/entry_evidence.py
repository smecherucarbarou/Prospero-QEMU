"""Reconcile partial entry-state captures without manufacturing unknown bits."""
from .boot_contract import PHASES,CLASSES


def reconcile(records,field,width,phase):
    if type(width) is not int or not 1<=width<=64 or phase not in PHASES:
        raise ValueError('Invalid field width/phase')
    full=(1<<width)-1;known=0;value=0;conflict=0;evidence=[];excluded=[]
    for record in sorted(records,key=lambda r:(r['field'],r['source'])):
        if record['field']!=field:continue
        if type(record['width']) is not int or record['width']!=width:raise ValueError('Conflicting field widths')
        mask=record['known_mask'];bits=record['value']
        if type(mask) is not int or not 0<=mask<=full:raise ValueError('Invalid known-bit mask')
        if record['phase'] not in {*PHASES,'unknown'} or record['classification'] not in CLASSES:
            raise ValueError('Invalid evidence phase/class')
        if not mask:
            if bits is not None:raise ValueError('Fully unknown capture must use null value')
            continue
        if type(bits) is not int or not 0<=bits<=full or not record.get('evidence') or record['classification']=='unknown':
            raise ValueError('Known bits need a bounded value and evidence')
        if record['phase']=='unknown' or PHASES[record['phase']]>PHASES[phase]:
            excluded.append(record['source']);continue
        conflict|=(value^bits)&known&mask
        value=(value&~mask)|(bits&mask);known|=mask
        evidence.append(dict(source=record['source'],classification=record['classification'],evidence=record['evidence']))
    return dict(value=value&known&~conflict,known_mask=known&~conflict,conflict_mask=conflict,
        width=width,evidence=evidence,later_or_unknown_phase_sources=excluded)


def compare_entry_models(requirements,models):
    seen=set();rows=[]
    for requirement in sorted(requirements,key=lambda r:r['id']):
        if requirement['id'] in seen:raise ValueError('Duplicate entry requirement')
        seen.add(requirement['id'])
        width=requirement['width'];mask=requirement['required_mask'];expected=requirement['expected']
        if type(width) is not int or not 1<=width<=64:raise ValueError('Invalid requirement width')
        if requirement['classification'] not in ('original_code','original_artifact','static_inference') or not requirement.get('evidence'):
            raise ValueError('Original requirement evidence required')
        full=(1<<width)-1
        if mask is None or expected is None:
            if mask is not None or expected is not None:raise ValueError('Unknown predicate must be fully null')
        elif type(mask) is not int or type(expected) is not int or not 0<mask<=full or not 0<=expected<=full:
            raise ValueError('Invalid requirement predicate bits')
        for model,records in sorted(models.items()):
            supplied=reconcile(records,requirement['field'],width,requirement['phase'])
            if mask is None:status='unknown_requirement'
            elif supplied['conflict_mask']&mask:status='source_conflict'
            elif (supplied['value']^expected)&supplied['known_mask']&mask:status='mismatch'
            elif supplied['known_mask']&mask!=mask:status='unknown_capture'
            else:status='matched'
            rows.append(dict(id=requirement['id'],field=requirement['field'],model=model,status=status,
                requirement=requirement,supplied=supplied))
    statuses=('matched','mismatch','unknown_requirement','unknown_capture','source_conflict')
    return dict(schema='partial-entry-state-comparison-v1',rows=rows,
        counts={m:{s:sum(r['model']==m and r['status']==s for r in rows) for s in statuses} for m in sorted(models)},
        unknowns_are_confirmed_bugs=False,automatic_fix_authorized=False)
