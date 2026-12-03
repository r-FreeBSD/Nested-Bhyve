# Instructions for coding agents

These instructions are for agents and contributors changing an application created from this template. The README explains the app to people; this file explains how to plan, change, review, and verify its code.

## Before changing code

1. Read this file, the project README, and the relevant source, tests, packaging, and configuration. Check the working tree and trace the callers and data flow for the code you will change.
2. Restate the user outcome and write a short acceptance checklist. Include ordinary use and relevant failure cases such as invalid input, cancellation, missing services, permission denial, and recovery after interruption.
3. For a new app or major feature, identify its users, main workflow, data handled, permissions needed, and what is out of scope. Check the r-FreeBSD project catalog, organization repositories, and FreeBSD packages for related work. Prefer collaboration or extending an existing app when it fits.
4. Make the smallest complete change. Follow established patterns, preserve existing interfaces and user data, and avoid speculative features, dependencies, or abstractions.

## Write maintainable code

- Prefer clear names, direct control flow, and small functions with one understandable job. Optimize for the next maintainer being able to explain the code.
- Reuse existing project helpers and dependencies before adding new ones. Check new dependencies for FreeBSD support, maintenance, security, build requirements, and license.
- Keep changes focused. Update only affected callers, tests, documentation, and packaging. Do not mix unrelated cleanup into feature work.
- Handle errors where they occur and give users a useful, safe explanation. Do not hide failures or claim success when an operation only partially completed.
- Comment only when code cannot clearly express an important reason or constraint. For a known shortcut, state its limit and when it needs replacing.

## Treat FreeBSD as the target

Linux success does not establish FreeBSD support. Before choosing APIs or claiming compatibility, identify and check the intended FreeBSD release, architecture, desktop, and installation path.

- Use portable interfaces where practical and isolate platform-specific behavior. Do not assume Linux APIs, GNU userland, Linux filesystem paths, systemd, or Linux package tools exist.
- Check that native libraries and dependencies build and work on the stated FreeBSD target. Document platform gaps and exact build and run instructions.
- Follow FreeBSD packaging conventions and standard user data locations. Do not write user data into application or system directories.
- Run the application as an ordinary user. Privileged work must be narrowly scoped and separately invoked; never run the entire GUI as root.

## Build security and privacy in

Before implementation, identify the data and assets being protected, trust boundaries, likely misuse or failure cases, and the impact of a boundary failure. Use that assessment to guide the design.

- Treat files, archives, network responses, command arguments, environment variables, IPC messages, and imported settings as untrusted. Validate at boundaries, cap sizes and time, and fail safely.
- Request only the permissions and data the feature needs. Explain sensitive collection or network transmission to users; do not send data unexpectedly.
- Use safe file operations. Respect user-selected paths, check ownership and permissions for sensitive files, avoid unsafe symlink traversal, and write important files atomically. Do not use predictable temporary names for sensitive data.
- Execute programs with argument APIs, not shell interpolation. Constrain executable paths and inputs, and handle timeouts, cancellation, and child-process failures. Never build a privileged helper that accepts arbitrary commands.
- Keep network listeners, telemetry, and background services off unless required by the product. When required, document data flow, authentication, exposure, and lifecycle. Use encrypted authenticated connections; do not weaken certificate checks.
- Use maintained cryptographic libraries and standard protocols. Never invent cryptography or expose credentials and private data in logs, screenshots, test fixtures, or diagnostics.
- Store reusable secrets in the supported desktop wallet, such as KWallet where available. Ask before saving a secret, retrieve it only when needed, and let users forget it. Never silently fall back to plaintext.
- Keep failures visible and recoverable without exposing secrets. Fail closed when required authentication, authorization, or security services are unavailable.

### Choose system authentication for its purpose

Confirm that the facility exists on the target FreeBSD release and desktop session before relying on it.

- Use **PAM** only when the app itself needs to authenticate a user against the configured system stack. Never read or store password hashes, bypass policy, or treat authentication as permission to perform privileged work.
- Use **polkit** only for user-approved, narrowly defined privileged actions when a compatible FreeBSD service and agent are available. Validate every request inside the helper; never use polkit as a general privilege switch.
- PAM authenticates identity, a wallet stores secrets, and polkit authorizes specific privileged actions. Do not substitute one for another. If a facility is unavailable, document the gap and choose an explicit safe alternative.

## Make GUI changes fit the desktop and its users

Use the active FreeBSD desktop's theme colors, widget styles, and system fonts. Prefer native theme integration and respond to appearance changes when supported. Avoid hard-coded palettes, forced styles, or bundled fonts unless a documented platform limitation requires a restrained fallback. Preserve contrast, focus visibility, and readable scaling.

Accessibility is part of correctness:

- Use semantic controls with accessible names, roles, states, and descriptions.
- Keep a logical reading and focus order. Support keyboard-only use, visible focus, and no keyboard traps.
- Give meaningful icons and status indicators text alternatives. Never communicate meaning through color alone.
- Support text and interface scaling, respect reduced motion where available, and announce errors, progress, dialogs, and changing status to assistive technology.
- Verify the complete GUI workflow by keyboard. Inspect it with the target desktop's available screen reader or accessibility inspector when possible. Record the desktop, toolkit, and assistive technology actually checked; do not claim support based only on a successful build.

## Preserve license and source provenance

The template defaults to the **MIT License**. The supported community choices are **MIT**, **Apache-2.0**, **BSD-2-Clause**, and **BSD-3-Clause**. Read the selected license and update the LICENSE file and project documentation in the same change when changing it.

Check the exact license and origin of every reused source file, dependency, font, icon, image, and other asset. FreeBSD source files can carry different copyright and license terms; the operating system's name or general license description does not determine the terms of an individual file. Preserve notices and required attribution. If provenance or obligations are unclear, do not copy or redistribute the material until it is reviewed.

## Test the behavior and report evidence

Choose checks based on risk and user-visible behavior. Add or update focused tests for new logic and regressions. Include malformed input, permission failures, cancellation, and interrupted operations when relevant. Use synthetic data, and verify secrets do not appear in logs or diagnostics.

Before handoff:

1. Run relevant formatting, static checks, and focused tests available in the project.
2. Build on FreeBSD, or say clearly if the build was checked only on another system.
3. Exercise the real workflow on the stated target when possible, including important failure and recovery paths.
4. For a GUI, inspect the running app at useful display and text scales and check theme behavior, keyboard operation, and accessibility.
5. For packaging changes, verify clean install, ordinary-user launch, and affected upgrade or removal behavior.

Report evidence precisely: source review, tests, Linux build, FreeBSD build, FreeBSD runtime, GUI workflow, and package/install checks are different claims. Name the versions and environments checked, and list anything not checked. Review the final diff for unrelated edits, accidental secrets, missing attribution, and compatibility or data changes.

## Handoff

Summarize what changed, why, important design decisions, checks actually run, supported FreeBSD targets demonstrated, and remaining limitations. Never describe a feature or platform as supported beyond the evidence.
