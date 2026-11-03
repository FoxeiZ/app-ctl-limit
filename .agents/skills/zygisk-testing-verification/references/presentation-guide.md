# Result Presentation & Artifact Guide

This document defines conventions and templates for presenting module verification results and evidence to the user.

---

## 1. Walkthrough Artifact Structure

Always maintain and update `walkthrough.md` in the conversation artifact directory (`<appDataDir>/brain/<conversation-id>/walkthrough.md`).

### Structure Template:
```markdown
# Walkthrough: <Feature or Fix Title>

## 1. Problem Statement & Root Cause
- Describe observed behavior (crash, missing parameter, layout issue).
- Include tombstone excerpts or error messages when relevant.
- Explain the underlying technical cause.

## 2. Implementation Changes
- Summarize changes by subsystem (Java layer, JNI/Native, IPC/Companion, CLI).
- Include file links with line references where applicable.

## 3. Deployment & Environment Verification
- Toolchain used: `uv run python build.py ...`
- SELinux state: Enforcing
- Root solution: KernelSU / Magisk
- Target package: `<package_name>`

## 4. On-Device Verification Evidence
- Embed screenshot carousels.
- Detail observed layout and metric changes.
- Provide logcat initialization snippets.

## 5. Ground-Truth Data Validation
- Compare HUD readouts against hardware timestamps when measuring performance.
```

---

## 2. Screenshot Carousels

Use GitHub Flavored Markdown carousel syntax for multi-state visual comparisons:

````markdown
````carousel
![Bottom-Right Alignment (offset-x: 150px, offset-y: 200px)](<absolute_path_to_image_1.png>)
<!-- slide -->
![Top-Left Alignment (offset-x: 50px, offset-y: 80px)](<absolute_path_to_image_2.png>)
<!-- slide -->
![Negative Offset (offset-x: -30px, offset-y: -45px)](<absolute_path_to_image_3.png>)
````
````

### Rules for Image Artifacts:
- Store pulled screenshots exclusively in the conversation artifact directory (`<appDataDir>/brain/<conversation-id>/`).
- Use absolute paths in image markdown links.
- Clean up temporary files on the device (`/data/local/tmp/`) after pulling.
- Never commit image dumps into git repositories.

---

## 3. SurfaceFlinger Ground-Truth Calculation

To validate that the overlay reflects real physical display rates rather than static configuration values:

```bash
# pull frame presentation latencies for the active layer
adb shell dumpsys SurfaceFlinger --latency <LayerName>
```

### Calculation Method:
1. First line contains refresh period in nanoseconds (e.g. `16666666` for 60Hz).
2. Subsequent lines have 3 timestamps: `app_draw`, `vsync`, `hardware_present`.
3. Compute the delta between consecutive `hardware_present` timestamps.
4. Calculate physical FPS: `1,000,000,000 / avg_delta_ns`.
5. Verify that this calculated hardware FPS matches the in-app overlay readout.
