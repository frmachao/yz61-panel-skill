"""Supported build hosts; Windows users can run the Linux workflow in WSL."""
import platform


def host_ids(system=None, machine=None):
    """Return (Go OS, Go arch, Zig host suffix) for the running host."""
    system = platform.system() if system is None else system
    machine = (platform.machine() if machine is None else machine).lower()
    os_id = {"Darwin": ("darwin", "macos"), "Linux": ("linux", "linux")}.get(system)
    arch = {
        "arm64": ("arm64", "aarch64"),
        "aarch64": ("arm64", "aarch64"),
        "amd64": ("amd64", "x86_64"),
        "x86_64": ("amd64", "x86_64"),
    }.get(machine)
    if os_id is None or arch is None:
        raise RuntimeError(f"Unsupported build host: {system}/{machine}; use macOS or Linux (including WSL), arm64 or x86_64")
    return os_id[0], arch[0], f"{arch[1]}-{os_id[1]}"
