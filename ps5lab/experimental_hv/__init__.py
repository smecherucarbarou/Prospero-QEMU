"""Original lab ABI on QEMU TCG's SVM model; no Sony platform services."""
from .services import laboratory_registry
from .dispatcher import Dispatcher

__all__=['Dispatcher','laboratory_registry']
