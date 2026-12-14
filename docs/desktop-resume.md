# Automatic desktop and review resume

Configured on 2026-12-13 for Ryan's GNOME desktop, GDM 50.3,
GNOME Terminal 3.60, systemd 259.10 and Codex CLI 0.177.4.

GDM logs in `ryan`. The desktop autostart opens a maximized terminal in
`/optimize-drivers`, then a fixed launcher starts Codex directly through sudo
as root. The user explicitly approved direct root execution after the systemd
handoff failed.
It resumes conversation `01a270b0-5b4b-7771-a093-3d60616bab95`, with
`--sandbox danger-full-access --ask-for-approval never`, and submits the
configured “Reboot completed” continuation message. It does not use `--last`.
If Codex exits, the terminal remains open as Ryan in the project directory.

The same launcher appears as **Resume driver review** in the applications menu.
It can also be opened with:

```sh
/usr/libexec/optimize-drivers-open-review-terminal
```

Configuration and evidence:

- `/etc/gdm/custom.conf`: automatic login for Ryan.
- `/home/ryan/.config/autostart/optimize-drivers-review.desktop`: desktop launch.
- `/etc/optimize-drivers/review-session.json`: root-private session, directory,
  installed Codex/Node paths and continuation prompt.
- `/etc/optimize-drivers/test-campaign.json`: active test phase and completion
  requirement. Power/BIOS optimization is deferred until the tests pass.
- `/usr/libexec/optimize-drivers-resume-review`: root-owned fixed launcher.
- `/etc/sudoers.d/optimize-drivers-review`: passwordless access to that launcher
  with no arguments, `--check` or `--no-message`; arbitrary arguments are rejected.
- `/var/lib/optimize-drivers/autoresume/events.jsonl`: synced UTC/boot-ID events.
- `journalctl -t optimize-drivers-resume`: launcher exit status. The current
  launcher does not create an `optimize-drivers-codex.service`.
- `state/login-resume-backups/20261213T193949Z/`: original GDM configuration,
  created-file inventory and the prior mode of an existing sudoers file.

The launcher is installed under `/usr/libexec`, whose parent directories are
root-owned and not writable by other users. A pre-existing sudoers file had
mode 0640; it was backed up and corrected to 0440 without changing its rule.
SELinux remains enforcing. No general passwordless sudo rule was added.

The first fresh boot confirmed automatic desktop login and terminal launch,
but actual Codex execution failed with `203/EXEC`: SELinux denied PID 1's direct
execution of the script labeled `admin_home_t` under `/root/.nvm`. The earlier
check ran through a system-installed Python helper, so it did not reproduce
the real executable entry point. This was a gap in that validation.

The corrected direct-root route has now opened **the real Codex TUI** in a GUI
terminal with this exact session, the requested flags, UID 0, a real PTY and cwd
`/optimize-drivers` (event 2026-12-13T21:59:22Z, PID 24985 in that boot).
It was opened with `--no-message` to avoid submitting a duplicate prompt while
the review was active. The automatic route supplies the continuation prompt.
SELinux remains enforcing; no home-directory relabeling or policy exception
was used. Fresh boot `f5899ba8-edb7-4dfe-95c2-e3f0e5b79e89` then verified the
complete automatic route at 22:20:13 UTC: GDM active, native Codex PID 6719,
UID 0, cwd `/optimize-drivers`, exact conversation UUID, and the continuation
message delivered into that conversation without manual input.

The campaign remains enabled until all eleven required bounded stages pass on
one clean boot, including any additional selected diagnostic stages. At each
automatic terminal launch, `campaign-next` verifies desktop health, cleanup
and artifact hashes, and leaves stock selected throughout the review session.
Immediately before a reviewed planned restart, run
`scripts/campaign-next --select-reviewed 'Evidence and changed cause for this trial'`
to validate recovery arguments and arm one diagnostic boot. This closes the
earlier gap where a crash during the review session could consume a newly armed
trial. The saved GRUB default remains stock. Unsafe timeouts, incomplete cleanup,
kernel errors or stale artifacts retain stock recovery. The helper never
initiates a reboot; the resumed review investigates results before another
planned restart. Its records are under `state/test-campaign/<boot-id>/`.
Failed, skipped, missing, interrupted or duplicate stages cannot finish the
campaign. Nine offline campaign tests cover completion and boot selection,
including automatic launch retaining stock and unsafe cleanup refusing a trial.

To stop automatic launch, remove or disable the user autostart desktop file.
To pause the test campaign, set `enabled` to false in its configuration and run
`sudo /optimize-drivers/scripts/restore-normal-boot` to clear the next trial.
To stop automatic login, set `AutomaticLoginEnable=False` in the GDM config.
The backup's `created-files.json` lists the added files for a complete uninstall.
Do not restart GDM merely to apply a setting while desktop work is active.

References checked 2026-12-13: [GNOME automatic login](https://help.gnome.org/system-admin-guide/login-automatic.html),
[Codex CLI reference](https://learn.chatgpt.com/docs/developer-commands?surface=cli),
and [systemd-run](https://www.freedesktop.org/software/systemd/man/latest/systemd-run.html).
The original systemd options were checked against installed 259.10, but those
checks missed the executable-label difference described above. The corrected
launcher removes that handoff. GNOME Terminal and sudo syntax were checked
against installed help/manpages and actual GUI execution.
