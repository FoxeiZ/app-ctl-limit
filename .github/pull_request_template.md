## Summary

<!-- Describe what this PR changes and why. -->

## Verification Checklist

- [ ] Python checks pass (`uv run ruff check --no-fix build.py tests/test_build.py`, `uv run pyright build.py tests/test_build.py`, `uv run python -m unittest discover -s tests -p "test_*.py" -v`)
- [ ] ShellCheck passes (`shellcheck template/*.sh scripts/*.sh`)
- [ ] Host C++ unit tests pass (`tests/CMakeLists.txt` / `test_core`)
- [ ] Release Android build and static ELF gate pass (`uv run python build.py -t release zip`)
- [ ] Probe APK builds cleanly (`uv run python build.py probe`)
- [ ] On-device verification completed under `SELinux Enforcing` (if native hooks, companion, or CLI behavior changed)

## Notes for Reviewers

<!-- Mention any device-specific behavior, config migrations, or follow-up items. -->
