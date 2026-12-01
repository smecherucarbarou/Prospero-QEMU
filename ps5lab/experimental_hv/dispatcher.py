"""Service planning oracle; the independent executable backend runs in guest host mode."""
from .state import Outcome,Result
from .services import ABI_VERSION,ERR_ARGUMENT,ERR_UNSUPPORTED


class Dispatcher:
    def __init__(self,registry,*,enabled=False):self.registry=registry;self.enabled=enabled
    def inspect_selector(self,selector):
        """Read-only registry discovery; never manufactures a VMEXIT or applies a result."""
        if type(selector) is not int or not 0<=selector<1<<64:raise ValueError('Invalid selector width')
        binding=self.registry.bindings.get(selector)
        return dict(selector=selector,registered=binding is not None,
            namespace=binding[0].namespace if binding else None,dispatch_performed=False,
            result_applied=False,resume_authorized=False)
    def dispatch(self,state,memory):
        if not self.enabled:return Result(Outcome.EXCEPTION,exception=6,reason='Laboratory intercept disabled')
        error=state.validation_error()
        if error:return Result(Outcome.INVALID_STATE,reason=error)
        if not state.registers['efer']&0x1000:return Result(Outcome.EXCEPTION,exception=6,reason='SVM disabled')
        if state.registers['rbx']!=ABI_VERSION:return Result(Outcome.ERROR,ERR_ARGUMENT,reason='Unsupported lab ABI version')
        binding=self.registry.bindings.get(state.registers['rax'])
        if binding is None:return Result(Outcome.UNSUPPORTED,ERR_UNSUPPORTED,reason='Selector is not registered')
        spec,handler=binding;result=handler(state,memory)
        if not set(result.outputs)<=set(spec.output_registers):raise ValueError('Service wrote undeclared output')
        if result.writes and spec.memory_access=='none':raise ValueError('Undeclared service memory effect')
        if result.resumable and (type(result.status) is not int or not 0<=result.status<1<<64):raise ValueError('Invalid explicit result status')
        if result.outcome in (Outcome.ERROR,Outcome.UNSUPPORTED) and result.status==0:raise ValueError('Error cannot be success')
        if result.outcome in (Outcome.ERROR,Outcome.UNSUPPORTED) and result.writes:raise ValueError('Failed lab requests cannot commit writes')
        if result.outcome==Outcome.HANDLED and result.status!=0:raise ValueError('Handled ABI result must be zero')
        for write in result.writes:
            data=bytes.fromhex(write['bytes_hex']);at=write['address']
            memory.validate(at,len(data),write=True)
            ranges=[(state.registers[base],state.registers[size],access,owner,limit) for base,size,access,owner,limit in spec.memory_ranges]
            ranges += [(state.registers[base]+offset,size,access,owner,size) for base,offset,size,access,owner in spec.fixed_memory_ranges]
            for base,address_offset,size_offset,access,owner,limit in spec.indirect_memory_ranges:
                pointer=state.registers[base]
                address=int.from_bytes(memory.read(pointer+address_offset,8),'little')
                size=int.from_bytes(memory.read(pointer+size_offset,8),'little')
                memory.validate(address,size,write=access=='write',owner=owner)
                ranges.append((address,size,access,owner,limit))
            if not any(access=='write' and base<=at<at+len(data)<=base+size and len(data)<=limit
                       and memory.validate(at,len(data),write=True,owner=owner) for base,size,access,owner,limit in ranges):
                raise ValueError('Service exceeded declared memory side effects')
        return result
