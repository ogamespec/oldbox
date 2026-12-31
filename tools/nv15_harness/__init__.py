"""Research harness for the NVIDIA NV15 (GeForce2 GTS) 3D interface.

This package contains host-side conformance helpers.  It is deliberately not
wired into the oldbox Machine: it models and checks the documented register
programming interface, not a full GeForce2 device.
"""

from .packet import (
    BindObject,
    CommandDecoder,
    DecodeError,
    Nv15Class,
    PushBuilder,
    Write,
    encode_header,
)
from .registry import Field, Register, Registry, default_registry
from .state import Nv15State

__all__ = [
    "BindObject",
    "CommandDecoder",
    "DecodeError",
    "Field",
    "Nv15Class",
    "Nv15State",
    "PushBuilder",
    "Register",
    "Registry",
    "Write",
    "default_registry",
    "encode_header",
]
