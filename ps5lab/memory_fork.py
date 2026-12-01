"""Private writable state for native preflight; immutable owner metadata is shared."""
import copy


def fork_native_memory(memory):
    # Preflight mutates owned RAM, byte overrides, A/D receipts, and derived
    # translation caches. It never installs owners/mappings or edits metadata.
    model=copy.copy(memory)
    for name,value in memory.__dict__.items():
        if isinstance(value,dict):setattr(model,name,value.copy())
        elif isinstance(value,list):setattr(model,name,value.copy())
        elif isinstance(value,set):setattr(model,name,value.copy())
        elif isinstance(value,bytearray):setattr(model,name,bytearray(value))
    model.buffers=[bytearray(buffer) for buffer in memory.buffers]
    model.changed=dict(memory.changed)
    model.cr3_access_entries=dict(getattr(memory,'cr3_access_entries',{}))
    model.firmware_walk_cache={}
    return model
