; SPDX-License-Identifier: MIT
; Reuse the validated SVM bootstrap, observer labels and authored guest framework.
%define EXPERIMENTAL_HV 1
%define PAYLOAD_INIT_BASE 0x70000
%define PAYLOAD_INIT_BYTES 0x2000
%include "vmmcall-hle-probe.asm"
