"""Verify the complete comparison tree before deriving the product NCCL build."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def run(*args, cwd):
    subprocess.run(args, check=True, cwd=cwd, timeout=10800)


def inventory(tree):
    return {path.relative_to(tree).as_posix(): digest(path)
            for path in tree.rglob("*") if not path.is_dir()}


def prepare(package, checkout, work, lock):
    comparison = work / "publication"
    product = work / "distributed"
    shutil.copytree(checkout, comparison, ignore=shutil.ignore_patterns(".git"), symlinks=True)
    for name in ("provenance/nccl-source.sha256", "patches/nccl-write-publication.patch",
                 "patches/nccl-distributed.patch", "nccl_source.py", "nccl_publication_check.cpp", "licenses/NCCL",
                 "licenses/NCCL-ThirdParty", "licenses/VRAMShare"):
        if digest(package / name) != lock["input_sha256"]["platform/gpu-dma/" + name]:
            raise RuntimeError("NCCL input changed: " + name)
    run("git", "apply", package / "patches/nccl-write-publication.patch", cwd=comparison)
    expected = {}
    for line in (package / "provenance/nccl-source.sha256").read_text().splitlines():
        sha, name = line.split("  ", 1)
        expected[name] = sha
    if inventory(comparison) != expected or os.readlink(comparison / "pkg/debian/copyright") != "../../LICENSE.txt":
        raise RuntimeError("complete NCCL comparison inventory differs")
    shutil.copytree(comparison, product, symlinks=True)
    run("git", "apply", package / "patches/nccl-distributed.patch", cwd=product)
    expected.update(lock["distributed_sha256"])
    if inventory(product) != expected:
        raise RuntimeError("distributed NCCL source differs")
    return comparison, product


def build():
    package = Path(__file__).resolve().parent
    lock = json.loads((package / "sources.lock.json").read_text())
    selection = lock["sources"]["nccl-vramshare"]
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        checkout = work / "checkout"
        checkout.mkdir()
        run("git", "init", "-q", cwd=checkout)
        run("git", "fetch", "--depth=1", "--no-tags", selection["url"], selection["commit"], cwd=checkout)
        run("git", "checkout", "--detach", selection["commit"], cwd=checkout)
        _, product = prepare(package, checkout, work, lock)
        output = Path("/opt/mmltk-nccl")
        run("make", "-C", "src", "-j4", "lib", "BUILDDIR=" + str(output),
            "CUDA_HOME=/usr/local/cuda", "NVCC=/usr/local/cuda/bin/nvcc",
            "NVCC_GENCODE=-gencode=arch=compute_86,code=sm_86 -gencode=arch=compute_89,code=sm_89 "
            "-gencode=arch=compute_89,code=compute_89",
            cwd=product)
        library = output / "lib" / ("libnccl.so." + selection["version"])
        if (output / "lib/libnccl.so.2").resolve(strict=True) != library:
            raise RuntimeError("wrong NCCL product SONAME")
        probe = output / "mmltk-nccl-check"
        # A non-PIC function address may name the executable's PLT entry.
        # The validator must identify the loaded NCCL definition with dladdr.
        run("g++", "-std=c++23", "-O2", "-fPIC", "-pie", package / "nccl_publication_check.cpp",
            '-DMMLTK_SELECTED_NCCL="/opt/nvidia/lib/' + library.name + '"',
            "-Wl,--disable-new-dtags,-rpath,$ORIGIN/../lib", "-L" + str(output / "lib"),
            "-lnccl", "-ldl", "-o", probe, cwd=product)
        receipt = dict(probe="/opt/nvidia/libexec/" + probe.name, probe_sha256=digest(probe),
                       commit=selection["commit"], version=selection["version"], library=library.name,
                       sha256=digest(library), header=digest(output / "include/nccl.h"),
                       patch=digest(package / "patches/nccl-distributed.patch"),
                       comparison=digest(package / "provenance/nccl-source.sha256"),
                       sources=lock["distributed_sha256"])
        (output / "selection.json").write_text(json.dumps(receipt, sort_keys=True) + "\n")


if __name__ == "__main__":
    build()
