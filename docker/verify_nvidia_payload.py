#!/usr/bin/env python3
"""Verify the selected vendor payload in its owned Ubuntu image."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

from nvidia_payload import file_sha256, elf_environment, library_directories, payload_file


## Validate the materialized payload against the selected manifest, artifact inventory and runtime
## requirements.
def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=("development", "runtime"), required=True)
    parser.add_argument("--packaged", action="store_true")
    args = parser.parse_args()
    record = json.loads(Path("/usr/share/mmltk/nvidia-payload.json").read_text())
    manifest = record["manifest"]
    if record["selection_sha256"] != Path("/usr/share/mmltk/nvidia-selection.sha256").read_text().strip():
        raise RuntimeError("wrong donor selection digest")
    for name, digest in record["artifacts"].items():
        if file_sha256(name) != digest:
            raise RuntimeError(f"vendor artifact identity mismatch: {name}")
    selected = record["nccl"]
    if selected["path"] != manifest["native_root"] + "/lib/" + selected["library"] or (
            selected["sha256"] != record["artifacts"][selected["path"]] or
            selected["sha256"] == selected["donor"]["sha256"]):
        raise RuntimeError("distributed NCCL identity mismatch")
    probe = Path(manifest["native_root"]) / "libexec/mmltk-nccl-check"
    if (str(probe) != selected["probe"] or not os.access(probe, os.X_OK)
            or selected["probe_sha256"] != record["artifacts"][str(probe)]):
        raise RuntimeError("unexpected publication probe")
    expected = Path(selected["path"])
    if {p.resolve(strict=True) for p in expected.parent.glob("libnccl.so*")} != {expected}:
        raise RuntimeError("ambiguous NCCL library")
    if args.mode == "development" and selected["header"] != record["artifacts"][manifest["native_root"] + "/include/nccl.h"]:
        raise RuntimeError("distributed NCCL header mismatch")
    if record["mode"] != args.mode:
        raise RuntimeError("payload mode mismatch")
    if os.uname().machine != "x86_64" or f'VERSION_ID="{manifest["ubuntu"]}"' not in Path("/etc/os-release").read_text():
        raise RuntimeError(f"owned image must be Ubuntu {manifest['ubuntu']} Linux/amd64")
    roots = [Path(manifest[name]) for name in ("cuda_root", "torch_root", "python_root", "native_root", "tensorrt_root")]
    roots.append(Path("/opt/onnxruntime"))
    for root in map(Path, manifest["audited_native_roots"]):
        roots.extend((root, root.parent / "share"))
    if args.packaged:
        roots.append(Path("/opt/mmltk"))
    checked = set()
    errors = []
    for root in roots:
        for path in root.rglob("*"):
            if path in checked:
                continue
            checked.add(path)
            if ((path.is_file() or path.is_symlink())
                    and not payload_file(manifest, path, args.mode)):
                errors.append(f"excluded file in {args.mode} payload: {path}")
            if path.is_symlink():
                if not path.exists():
                    errors.append(f"dangling payload symlink: {path}")
                continue
            if not path.is_file():
                continue
            with path.open("rb") as stream:
                if stream.read(4) != b"\x7fELF":
                    continue
            # ldd reports the image loader's actual resolution, including each
            # object's RUNPATH and transitive dependencies. Driver libraries
            # are injected only when a GPU container starts.
            result = subprocess.run(["ldd", str(path)], capture_output=True, text=True,
                                    env=elf_environment(manifest, path, os.environ))
            diagnostic = result.stdout + result.stderr
            if result.returncode and not any(message in diagnostic for message in ("not a dynamic executable", "statically linked")):
                errors.append(f"payload loader failure: {path}: {diagnostic.strip()}")
            for line in result.stdout.splitlines():
                if "=> not found" in line and line.split()[0] not in manifest["external_driver_libraries"]:
                    errors.append(f"unresolved payload dependency: {path}: {line.strip()}")
    if errors:
        raise RuntimeError("\n".join(errors))
    if args.mode == "development":
        if not (Path(manifest["cuda_root"]) / "bin/nvcc").is_file():
            raise RuntimeError("development payload lacks NVCC")
    helper = Path(manifest["torch_root"]) / "bin/torch_shm_manager"
    if not helper.is_file() or not os.access(helper, os.X_OK):
        raise RuntimeError("payload lacks required Torch shared-memory manager")
    expected_paths = library_directories(manifest)
    actual_paths = os.environ.get("LD_LIBRARY_PATH", "").split(":")
    if [path for path in actual_paths if path in expected_paths] != expected_paths:
        raise RuntimeError("loader search order disagrees with the canonical manifest")
    site = Path(f"/usr/local/lib/python{manifest['python_abi']}/dist-packages/mmltk-nvidia.pth")
    if site.read_text() != manifest["python_root"] + "\n":
        raise RuntimeError("Python site registration disagrees with the canonical manifest")
    if Path("/etc/ld.so.conf.d/mmltk-nvidia.conf").read_text() != "\n".join(expected_paths) + "\n":
        raise RuntimeError("loader registration disagrees with the canonical manifest")
    # Import on CPU during image construction still exercises Torch's native
    # initialization and NumPy ABI without requiring the injected GPU driver.
    # Match the checkpoint bridge's sanitized environment; isolated Python
    # additionally proves imports cannot come from the workspace or user site.
    python_environment = os.environ.copy()
    for name in ("PYTHONPATH", "LD_LIBRARY_PATH"):
        python_environment.pop(name, None)
    subprocess.run([sys.executable, "-I", "-B", "-c", "import torch,numpy,importlib.metadata; "
                    f"assert torch.__version__ == {manifest['donor_metadata']['torch_runtime_version']!r}; "
                    "assert importlib.metadata.version('torch') == "
                    f"{manifest['donor_metadata']['torch_distribution_version']!r}; "
                    "assert torch.distributed.is_nccl_available(); "
                    "from pathlib import Path; "
                    "assert {line.split()[-1] for line in Path('/proc/self/maps').read_text().splitlines() "
                    f"if '/libnccl.so' in line}} == {{{selected['path']!r}}}; "
                    "assert torch.distributed.FileStore and torch.distributed.ProcessGroupNCCL; "
                    "assert torch._C._GLIBCXX_USE_CXX11_ABI; "
                    "assert torch.from_numpy(numpy.zeros((1,),dtype=numpy.float32)).numel() == 1; "
                    "x = torch.linspace(-1, 1, 1024); "
                    "assert torch.isfinite(torch.nn.functional.gelu(x)).all(); "
                    "assert torch.isfinite(torch.linalg.svdvals(torch.eye(8))).all()"],
                   env=python_environment, check=True)
    # Resolve the exact selected objects and the native symbols used by this image.
    import ctypes
    for soname, symbol in (("libcudart.so.13", "cudaImportExternalMemory"),
                           ("libnccl.so.2", "ncclGetVersion"),
                           ("libnvinfer.so.11", "getInferLibVersion")):
        module = ctypes.CDLL(soname)
        getattr(module, symbol)
        loaded = {line.split()[-1] for line in Path("/proc/self/maps").read_text().splitlines()
                  if "/" + soname in line}
        if soname == "libnccl.so.2":
            for entrypoint in ("ncclMmltkPublicationCheck","ncclMmltkPublicationObserve","ncclMmltkWriteTail","ncclMmltkWriteRectangle"):
                getattr(module, entrypoint)
            version = ctypes.c_int()
            expected = tuple(map(int, selected["version"].split(".")))
            if module.ncclGetVersion(ctypes.byref(version)) or expected != (
                    version.value // 10000, version.value // 100 % 100, version.value % 100):
                raise RuntimeError("unexpected NCCL ABI version")
            if loaded != {selected["path"]}:
                raise RuntimeError("wrong mapped NCCL object")
        if len(loaded) != 1 or loaded.pop() not in record["artifacts"]:
            raise RuntimeError(f"unexpected loaded object for {soname}")
    print(json.dumps({"payload_verified": args.mode, "donor": manifest["donor"], "versions": manifest["versions"]}))


if __name__ == "__main__":
    main()
