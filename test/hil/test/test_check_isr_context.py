#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# tools/check_isr_context.py on call graphs as gcc -fcallgraph-info writes them. Run directly.
import importlib.util
import pathlib
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
_spec = importlib.util.spec_from_file_location('check_isr_context', ROOT / 'tools' / 'check_isr_context.py')
cic = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cic)

DCD, USBD, TUSB = 'src/portable/synopsys/dwc2/dcd_dwc2.c', 'src/device/usbd.c', 'src/tusb.c'
TASK = {'tud_task_ext': cic.FORBIDDEN}   # blocking calls outside the interrupt are fine
KERNEL = (*cic.FORBIDDEN, 'xQueueGenericSendFromISR')


def ci(calls: dict) -> str:
    """One file's graph. A function is 'name', or 'path:name' for a static or weak one."""
    full = lambda func: f'{ROOT}/{func}' if ':' in func else func   # noqa: E731
    lines = ['graph: { title: "x.c"']
    for caller, callees in calls.items():
        lines.append(f'node: {{ title: "{full(caller)}" label: "{caller}\\nx.c:1:1" }}')
        for callee in callees:
            place = f'{ROOT}/lib/FreeRTOS-Kernel/include/queue.h' if callee in KERNEL else f'{ROOT}/src/x.h'
            lines.append(f'node: {{ title: "{callee}" label: "{callee}\\n{place}:1:1" shape : ellipse }}')
            lines.append(f'edge: {{ sourcename: "{full(caller)}" targetname: "{full(callee)}" label: "x.c:2:3" }}')
    return '\n'.join(lines + ['}'])


class CheckIsrContext(unittest.TestCase):
    def check(self, *files):
        with tempfile.TemporaryDirectory() as tmp:
            for i, calls in enumerate(files):
                (pathlib.Path(tmp) / f'{i}.c.ci').write_text(ci(calls))
            return cic.check(pathlib.Path(tmp))

    def assert_path(self, path, *files):
        errors, _ = self.check(TASK, *files)
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(path, errors[0])

    def assert_allowed(self, note, *files):
        errors, notes = self.check(TASK, *files)
        self.assertEqual(errors, [])
        self.assertTrue(any(note in n for n in notes), notes)

    def test_in_isr_wrappers(self):
        self.assert_allowed('usbd.c:queue_event -> xQueueGenericSend: calls the FromISR variant',
                            {'dcd_int_handler': ['dcd_event_handler', 'usbd_spin_lock']},
                            {'dcd_event_handler': [f'{USBD}:queue_event'], 'usbd_spin_lock': ['vPortEnterCritical'],
                             f'{USBD}:queue_event': ['xQueueGenericSend', 'xQueueGenericSendFromISR']})

    def test_fifo_mutex(self):
        self.assert_allowed('the graph cannot prove it', {'dcd_int_handler': ['tu_fifo_read_n_access_mode'],
                                                          'tu_fifo_read_n_access_mode': ['xQueueSemaphoreTake']})

    def test_an_exception_is_for_one_call_only(self):
        self.assert_path('vTaskDelay <- tu_fifo_read_n_access_mode <- dcd_int_handler',
                         {'dcd_int_handler': ['tu_fifo_read_n_access_mode'],
                          'tu_fifo_read_n_access_mode': ['xQueueSemaphoreTake', 'vTaskDelay']})

    def test_a_function_with_both_variants_that_is_not_listed(self):
        self.assert_path('xQueueGenericSend <- notify <- hcd_int_handler',
                         {'hcd_int_handler': ['notify'], 'notify': ['xQueueGenericSend', 'xQueueGenericSendFromISR']})

    def test_claim_in_the_interrupt(self):
        self.assert_path(f'tu_edpt_claim <- usbd_edpt_claim <- {DCD}:handle_bus_irq <- dcd_int_handler (x.c:2:3)',
                         {'dcd_int_handler': [f'{DCD}:handle_bus_irq.isra.0'],
                          f'{DCD}:handle_bus_irq.isra.0': ['usbd_edpt_claim']},
                         {'usbd_edpt_claim': ['tu_edpt_claim'], 'tu_edpt_claim': ['xQueueSemaphoreTake']})

    def test_delay_behind_a_weak_function(self):
        self.assert_path(f'vTaskDelay <- {TUSB}:tusb_time_delay_ms_api <- dcd_int_handler',
                         {'dcd_int_handler': ['tusb_time_delay_ms_api']},
                         {f'{TUSB}:tusb_time_delay_ms_api': ['vTaskDelay']})

    def test_strong_function_replacing_a_weak_one_of_the_callers_file(self):
        self.assert_path('vTaskDelay <- tud_event_hook_cb <- dcd_event_handler <- dcd_int_handler',
                         {'dcd_int_handler': ['dcd_event_handler']},
                         {'dcd_event_handler': [f'{USBD}:tud_event_hook_cb'], f'{USBD}:tud_event_hook_cb': []},
                         {'tud_event_hook_cb': ['vTaskDelay']})

    def test_class_driver_callback(self):
        self.assert_path('xQueueReceive <- audiod_xfer_isr', {'dcd_int_handler': [cic.INDIRECT]},
                         {'audiod_xfer_isr': ['xQueueReceive']})

    def test_gaps_are_reported(self):
        self.assert_allowed('call through a pointer in dcd_int_handler at x.c:2:3', {'dcd_int_handler': [cic.INDIRECT]})
        self.assert_allowed('SendFromISR is not ours', {'dcd_int_handler': ['xQueueGenericSendFromISR']})

    def test_an_incomplete_graph_fails(self):
        self.assert_path('dcd_int_handler calls helper, which has no call graph', {'dcd_int_handler': ['helper']})
        self.assertIn('no interrupt handler', self.check(TASK)[0][0])
        with tempfile.TemporaryDirectory() as tmp:
            (pathlib.Path(tmp) / 'dcd.c.ci').write_text(ci({'dcd_int_handler': []}) + '\nedge: { new: "format" }')
            (pathlib.Path(tmp) / 'audio_device.c.obj').touch()   # only a pointer leads to its callbacks
            errors, _ = cic.check(pathlib.Path(tmp))
        self.assertEqual(len(errors), 2, errors)
        self.assertIn('audio_device.c.obj: no .ci file', errors[0])
        self.assertIn('unknown record: edge: { new: "format" }', errors[1])


if __name__ == '__main__':
    unittest.main()
