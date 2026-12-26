#!/usr/bin/env python3
"""Fail if a blocking FreeRTOS call can be reached from the USB interrupt.

usage: check_isr_context.py EXAMPLE_BUILD_DIR...

Reads the .ci files gcc -fcallgraph-info writes next to the objects of FreeRTOS examples, and follows the calls from
the interrupt handlers and the class drivers' ISR callbacks. osal_*() is inlined, so its calls show as the kernel's.

Not covered:
- a wrong in_isr argument: the graph has calls, not their arguments
- calls through a pointer (listed) other than to the class drivers' callbacks, and callbacks no given example defines
- assembly, and functions of the places in EXCLUDED (listed)
- every other port, MCU and configuration

False alarms, and what to do:
- GCC titles static and weak functions alike, so a call to one also follows a global function of its name, and a weak
  function's body although another one replaces it: rename the static one, add the weak one's call to ALLOWED
- GCC inlined a function of ALLOWED into its caller: mark it TU_ATTR_NOINLINE
"""
import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HANDLER = re.compile(r'(dcd|hcd)_int_handler')
CALLBACK = re.compile(r'\w+_(xfer|sof)_isr')   # usbd_class_driver_t.xfer_isr and .sof, called through a pointer
FORBIDDEN = ('xQueueSemaphoreTake', 'xQueueReceive', 'xQueueGenericSend', 'vTaskDelay', 'vPortEnterCritical')
INDIRECT = '__indirect_call'
# Declared here, a function may lack a graph: the kernel, the vendor's SDK, the compiler and its C library
EXCLUDED = ('lib/FreeRTOS-Kernel/', 'hw/mcu/', '<built-in>', '/')

IN_ISR = 'calls the FromISR variant, or nothing, if in_isr is true; the graph cannot tell what the caller passes'
FIFO = 'the mutex is NULL on the side the ISR uses (tu_edpt_stream_init()); the graph cannot prove it'
# Only these calls, not everything their caller does
ALLOWED = {
    ('src/device/usbd.c:queue_event', 'xQueueGenericSend'): IN_ISR,
    ('src/host/usbh.c:usbh_queue_send', 'xQueueGenericSend'): IN_ISR,
    ('usbd_spin_lock', 'vPortEnterCritical'): IN_ISR,
    ('tu_fifo_read_n_access_mode', 'xQueueSemaphoreTake'): FIFO,
    ('tu_fifo_read_n_access_mode', 'xQueueGenericSend'): FIFO,    # its unlock
    ('tu_fifo_write_n_access_mode', 'xQueueSemaphoreTake'): FIFO,
    ('tu_fifo_write_n_access_mode', 'xQueueGenericSend'): FIFO,
}

NODE_RE = re.compile(r'node: \{ title: "([^"]+)" label: "[^"\\]*(?:\\n)?([^"]*)"( shape : ellipse)? \}')
EDGE_RE = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"(?: label: "([^"]*)")? \}')
FRAME_RE = re.compile(r'graph: \{ title: "[^"]*"|\}|')


def title(text: str) -> str:
    """'function', or 'path:function' as GCC titles a static or weak one; without the suffix of a clone (.isra.0)."""
    path, _, name = text.rpartition(':')
    name = name.split('.')[0]
    return f'{path.replace(f"{ROOT}/", "")}:{name}' if path else name


def bare(func: str) -> str:
    return func.rpartition(':')[2]


def read_graph(build_dir: Path) -> tuple:
    """(defined functions, functions declared in EXCLUDED, {caller: {callee: call site}}, errors)"""
    defined, foreign, calls = set(), set(), defaultdict(dict)
    errors = [f'{obj}: no .ci file, not built with -fcallgraph-info?' for obj in sorted(build_dir.rglob('*.c.obj'))
              if not obj.with_suffix('.ci').exists()]
    for file in sorted(build_dir.rglob('*.ci')):
        for line in file.read_text(errors='replace').splitlines():
            if m := EDGE_RE.fullmatch(line):
                calls[title(m[1])].setdefault(title(m[2]), (m[3] or '?').replace(f'{ROOT}/', ''))
            elif m := NODE_RE.fullmatch(line):
                if not m[3]:   # an ellipse is only declared
                    defined.add(title(m[1]))
                elif m[2].replace(f'{ROOT}/', '').startswith(EXCLUDED):
                    foreign.add(title(m[1]))
            elif not FRAME_RE.fullmatch(line):
                errors.append(f'{file}: unknown record: {line}')
    return defined, foreign, calls, errors


def check(build_dir: Path) -> tuple:
    """(errors, notes) of one example"""
    defined, foreign, calls, errors = read_graph(build_dir)
    if not any(HANDLER.fullmatch(func) for func in defined):
        errors.append(f'{build_dir}: no interrupt handler in a .ci file')
    in_file = defaultdict(list)
    for func in defined:
        if func != bare(func):
            in_file[bare(func)].append(func)

    caller_of = {func: None for func in sorted(defined)
                 if HANDLER.fullmatch(bare(func)) or CALLBACK.fullmatch(bare(func))}
    queue = list(caller_of)
    notes = set()
    for func in queue:   # grows
        for callee, site in calls[func].items():
            if callee == INDIRECT:
                notes.add(f'not followed: call through a pointer in {func} at {site}')
            elif (func, callee) in ALLOWED:
                notes.add(f'allowed: {func} -> {callee}: {ALLOWED[func, callee]}')
            elif callee in FORBIDDEN:
                path, up = [callee], func
                while up:
                    path.append(up)
                    up = caller_of[up]
                errors.append(f'{build_dir.name}: {" <- ".join(path)} ({site})')
            else:
                # a weak function's caller in the same file names the weak one, another file's only its bare name
                found = {callee, bare(callee)} & defined or in_file[callee]
                if not found and callee in foreign:
                    notes.add(f'not followed: {callee} is not ours')
                elif not found:
                    errors.append(f'{build_dir.name}: {func} calls {callee}, which has no call graph ({site})')
                for target in sorted(found):
                    if target not in caller_of:
                        caller_of[target] = func
                        queue.append(target)
    return errors, sorted(notes)


def main(dirs: list) -> int:
    if not dirs:
        print(__doc__, file=sys.stderr)
        return 2
    errors, notes = [], set()
    for build_dir in dirs:
        found, noted = check(Path(build_dir))
        errors += found
        notes.update(noted)
    print('\n'.join(sorted(notes)))
    print('not covered: wrong in_isr arguments, other callbacks, assembly, other ports and configurations')
    for error in errors:
        print(f'ERROR: {error}')
    print(f'{len(dirs)} examples, {len(errors)} errors')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
