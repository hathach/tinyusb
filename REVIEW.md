# Review policy

pr-review reads this file from the PR's base branch, never the PR's own copy.

## Dimensions

- correctness: logic, transfer state machines, endpoint bookkeeping, completion, error and edge paths, resource
  lifetime
- concurrency: interrupt and thread safety, work deferred to task context, shared-state races, reentrancy
- hardware conformance: register use against the reference manual, datasheet and errata through the read-doc skill, a
  missing erratum workaround included
- API, compatibility and conventions: public `tud_`/`tuh_` API and `CFG_` configuration, backward compatibility,
  examples, tests and docs kept in step, the repository's conventions, C99 with 2-space indent, no tabs and the
  include order included

## What counts as a defect

- An index, length or count taken from a descriptor, setup packet or transfer length used on a reachable path with no
  established bound.
- A new parser or protocol state machine without fuzz or HIL coverage.
- Work in an interrupt handler that requires task context, or class-driver callbacks invoked from interrupt context
  outside their supported ISR entry points, the device-class `sof` and `xfer_isr`.
- Competing submissions on one endpoint without the serialization the stack provides (`usbd_edpt_claim()` and
  `usbd_edpt_release()` where they apply).
- State shared between interrupt and task context read or written without the interrupt exclusion or ordering its other
  users rely on.
- Dynamic allocation in the stack.
- An ignored failure that lets execution continue with invalid state, or error handling inconsistent with the
  documented `TU_VERIFY`/`TU_ASSERT` distinction.
- A header that cannot compile with its required dependencies, or MCU-specific declarations exposed to unsupported
  targets because a required guard is missing.
- A change to a public API or `CFG_` macro without the examples' `tusb_config.h`, docs and tests that use it.

## Evidence

Every finding names `file:line` and a concrete trigger, the inputs or state that reach it, with its consequence. A
hardware claim cites the document and section read through `read-doc`; a lookup that could not run is pending. A
finding with no reproducible path, or a hardware claim no document confirms, is reported as a question, not a defect.

## Leave to CI

Do not repeat what CI and pre-commit already report (build, test, HIL, formatting, spelling and static-analysis
failures); a cause you verified independently is still a finding. Report what they cannot see: boards, `CFG_` options
and chips CI does not build or test, register use against the documents, and races its runs did not hit. On a fork PR,
PVS-Studio, SonarQube and the IAR builds do not run, and HIL runs the fork's firmware under the default branch's
harness, so a harness change gets no hardware validation there.

## Limits

- nits: 5
