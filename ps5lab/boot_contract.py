"""Evidence-aware contract comparison. Unknowns never authorize a boot fix.

Requirements state observable preconditions; they do not authenticate an
original loader. Runtime observations cannot satisfy earlier handoff phases.
"""
PHASES={'entry':0,'pre_pmap':1,'post_pmap':2,'runtime':3}
CLASSES={'original_code','original_artifact','static_inference','synthetic_loader',
         'synthetic_hardware','unknown'}


def validate_fact(fact):
    if fact.get('classification') not in CLASSES:raise ValueError('Missing/invalid evidence classification')
    if fact.get('phase') not in {*PHASES,'unknown'}:raise ValueError('Missing/invalid lifetime phase')
    if fact.get('known') not in (True,False) or type(fact.get('known')) is not bool:
        raise ValueError('Knowledge state must be explicit boolean')
    if fact['known'] and (fact.get('classification')=='unknown' or not fact.get('evidence') or fact.get('value') is None):
        raise ValueError('Known fact needs value, evidence and a non-unknown class')


def compare_contract(requirements,observations):
    """Compare caller-evidenced predicates, without mutating either input.

    `phase` is the earliest demonstrated availability of an observation; the
    caller must cite evidence that it remains applicable at the required phase.
    Evidence obligations describe gaps in our knowledge, not proprietary ABI
    requirements. Different minimums and bit masks are compatible constraints.
    """
    rows=[];seen={};groups={};conflict_keys=set()
    for requirement in requirements:
        name=requirement['id']
        if name in seen:raise ValueError('Duplicate requirement id')
        seen[name]=requirement
        if requirement.get('phase') not in PHASES or not requirement.get('evidence'):
            raise ValueError('Requirement must have evidence and an explicit phase')
        if requirement.get('classification') not in ('original_code','original_artifact','static_inference'):
            raise ValueError('A synthetic assumption is not an original requirement')
        if requirement.get('operation') not in ('equals','mask_contains','minimum') or requirement.get('expected') is None:
            raise ValueError('Invalid/unknown requirement predicate')
        if requirement.get('scope','execution_precondition') not in ('execution_precondition','evidence_obligation'):
            raise ValueError('Invalid requirement scope')
        if requirement['operation']!='equals' and (type(requirement['expected']) is not int or requirement['expected']<0):
            raise ValueError('Numeric constraints require nonnegative integers')
        key=(requirement['observation'],requirement['phase'])
        groups.setdefault(key,[]).append(requirement)
    for key,group in groups.items():
        equal=[r['expected'] for r in group if r['operation']=='equals']
        if not equal:continue
        value=equal[0]
        if any(type(v) is not type(value) or v!=value for v in equal):conflict_keys.add(key)
        for r in group:
            if r['operation']=='equals':continue
            expected=r['expected']
            if type(value) is not int or (value<expected if r['operation']=='minimum' else value&expected!=expected):
                conflict_keys.add(key)
    for requirement in requirements:
        key=(requirement['observation'],requirement['phase'])
        row=dict(id=requirement['id'],observation=requirement['observation'],phase=requirement['phase'],
            scope=requirement.get('scope','execution_precondition'),
            classification=requirement['classification'],requirement_evidence=requirement['evidence'],
            expected=requirement['expected'],operation=requirement['operation'])
        fact=observations.get(requirement['observation'])
        if key in conflict_keys:
            rows.append(dict(row,status='contradiction',reason='Incompatible requirements for the same observation/phase'));continue
        if fact is None:
            rows.append(dict(row,status='missing',reason='Required observation is absent'));continue
        validate_fact(fact);row.update(supplied=fact)
        if not fact['known'] or fact['phase']=='unknown':
            rows.append(dict(row,status='unknown',reason='No established value or lifetime'));continue
        if PHASES[fact['phase']]>PHASES[requirement['phase']]:
            rows.append(dict(row,status='contradiction',reason='A later runtime value cannot establish an earlier boot precondition'));continue
        value=fact['value'];expected=requirement['expected'];operation=requirement['operation']
        if operation=='equals':matches=type(value) is type(expected) and value==expected
        else:
            if type(value) is not int or type(expected) is not int:raise ValueError('Numeric predicates require integers, not booleans')
            matches=(value&expected)==expected if operation=='mask_contains' else value>=expected
        rows.append(dict(row,status='matched' if matches else 'mismatch',
            reason='Observed precondition satisfied' if matches else 'Supplied environment does not satisfy the demonstrated consumer precondition'))
    rows.sort(key=lambda x:x['id'])
    counts={status:sum(x['status']==status for x in rows) for status in
        ('matched','mismatch','missing','unknown','contradiction')}
    return dict(schema='evidence-boot-contract-comparison-v1',requirements=rows,counts=counts,
        all_preconditions_demonstrated=bool(rows) and all(x['status']=='matched' for x in rows if x['scope']=='execution_precondition') and any(x['scope']=='execution_precondition' for x in rows),
        producer_contents_ownership_required_for_any_fix=True,
        unknown_is_confirmed_bug=False,automatic_fix_authorized=False)
