## Summary
<!-- Concise description of the change and why it is needed -->

## Verification
- [ ] Built cleanly with `cmake --build build --config Release` (no new `/W4` warnings)
- [ ] `ctest --test-dir build -C Release --output-on-failure` passes
- [ ] Tested interactively in `sam3bg_studio.exe` (note GPU & VRAM tested)
- [ ] Checked compliance with `DESIGN_SYSTEM.md` and `docs/*`
