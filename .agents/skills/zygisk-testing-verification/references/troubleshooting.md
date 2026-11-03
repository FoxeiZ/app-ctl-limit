# Troubleshooting & Diagnostic Reference

This document details common failures encountered during Zygisk module development, on-device debugging techniques, and recovery procedures.

---

## 1. Tombstone Inspection & ART Aborts

When target processes terminate abruptly on startup without user-visible logs, ART has likely triggered a fatal abort.

### Retrieving Tombstones
```bash
# locate latest tombstone
adb shell su -c "ls -t /data/tombstones/ | head -n 5"

# read abort message and stack trace
adb shell su -c "cat /data/tombstones/<tombstone_name>"
```

### JNI Signature Mismatches (`NoSuchMethodError`)
Example tombstone signature:
```text
Abort message: 'No pending exception expected: java.lang.NoSuchMethodError:
no static method "Lthrottler/FpsOverlay;.configure(Landroid/app/Activity;IIIIIIIII)V"'
```

#### Diagnostic Steps:
1. Check Java method declaration in `java/throttler/FpsOverlay.java`.
2. Map each parameter to its JNI type descriptor:
   - `boolean` -> `Z`
   - `byte` -> `B`
   - `char` -> `C`
   - `short` -> `S`
   - `int` -> `I`
   - `long` -> `J`
   - `float` -> `F`
   - `double` -> `D`
   - `void` -> `V`
   - `Object` -> `Lpackage/Class;`
3. Count the parameters:
   - For example, `(Activity, 11 ints)` requires `"(Landroid/app/Activity;IIIIIIIIIII)V"`.
4. Check JNI caller in native C++:
   Ensure `env->GetStaticMethodID` signature matches the exact count.
5. Defensive exception clearing:
   Always check and clear exceptions immediately after JNI lookups to prevent fatal crashes if a method is missing:
   ```cpp
   if (env->ExceptionCheck()) {
       env->ExceptionClear();
       LOGE("failed to get method ID");
       return false;
   }
   ```

---

## 2. KernelSU Module Staging & Zygote Memory

### KernelSU `modules_update.img`
When `ksud module install <zip>` runs on an active device:
- KernelSU stages modified module files to `/data/adb/ksu/modules_update.img`.
- Active `/system/bin/zctl` and `/data/adb/modules/` remain mounted on lowerdirs from `modules.img`.
- The update is applied by KernelSU early in the next boot sequence when `modules_update.img` replaces `modules.img`.

### When Reboot is Required vs. Optional
- **Reboot Required (`-r`)**:
  - Any changes to native shared libraries (`libzygisk_throttler.so`). Zygisk injects into `zygote64` during boot; running apps fork from this memory state.
  - Any changes to DEX bytecode loaded by native code.
  - Any changes to JNI method signatures.
  - Updating `zctl` binary under KernelSU overlay mounts.
- **Reboot Optional**:
  - Live configuration modifications via `/data/adb/modules/zygisk_throttler/config.json` (handled via `stat.st_mtime` checks).
  - Live runtime commands dispatched via running `zctl`.

---

## 3. CLI Argument Parsing & Shell Escaping

### Negative Numbers in `zctl`
The CLI parser discriminates between option flags and numeric values:
- Option flags start with `-` followed by a non-digit (e.g. `-p`, `--offset-x`).
- Negative values start with `-` followed by a digit or decimal point (e.g. `-20`, `-0.5`).
- Standalone `--` terminates option processing and treats subsequent tokens as positional arguments.

### Quoting across Multiple Shell Layers
When invoking `zctl` through PowerShell and ADB:
```powershell
# incorrect: pipes and quotes get stripped or interpreted by powershell / sh
adb shell su -c "zctl set overlay -p <pkg> --template 'FPS: %fps% | %frame_time%ms'"

# correct: avoid naked pipes or use escaped delimiters
adb shell su -c "zctl set overlay -p <pkg> --template FPS:%fps%-%frame_time%ms"

# correct: pass single-quoted command string to adb shell
adb shell 'su -c "zctl set overlay -p <pkg> --offset-x -20 --offset-y -40"'
```
