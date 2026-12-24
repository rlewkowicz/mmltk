#include "src/common/io/file_digest.h"
#include "src/frameworks/process/subprocess_utils.h"
#include <csignal>
#include <chrono>
#include <unistd.h>
#include "src/test_support/subprocess_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <array>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <link.h>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/utsname.h>
namespace {
namespace io = mmltk::common::io;
namespace fs = std::filesystem;
using Json = nlohmann::json;
fs::path checkout() {
 const auto* root = std::getenv("MMLTK_REPO_ROOT");
 if (!root || !*root) throw std::runtime_error("GPU DMA inventory requires the checkout mount");
 return root;
}
std::string digest(const fs::path& file) { return io::sha256_hex(io::sha256_file(file)); }
Json read(const fs::path& file) {
 INFO(file);
 std::ifstream stream(file);
 REQUIRE(stream.good());
 return Json::parse(stream);
}
std::string scalar(const fs::path& file) {
 std::ifstream input(file);
 std::string result;
 REQUIRE(static_cast<bool>(input >> result));
 return result;
}
std::string isolated_host_script(std::string_view body) {
 return std::string(R"(
def isolate_host_paths(root):
    from pathlib import Path
    global BASE, LIVE, ARMING, CHECKING, IDENTITY, UBUNTU
    UBUNTU = False
    BASE = Path(root)
    LIVE = BASE / "run"
    ARMING = BASE / "arming.json"
    CHECKING = BASE / "checking.json"
    IDENTITY = "a"*64
def isolated_path(value):
    from pathlib import Path
    path = Path(value)
    return BASE / path.relative_to("/") if path.is_absolute() and not path.is_relative_to(BASE) else path
def refuses(fn, reason=None):
    try:
        fn()
    except (RuntimeError, FileNotFoundError) as error:
        assert reason is None or reason in str(error), str(error)
        return
    raise AssertionError("unexpected acceptance")
)") + std::string(body);
}
TEST_CASE("DMA package source, donor and setup inventory remain coherent", "[dma_package]") {
 auto directory = checkout() / "platform/gpu-dma";
 const auto lock = read(directory / "sources.lock.json");
 REQUIRE(lock.at("schema") == 2);
 for (const auto& [name, expected] : lock.at("input_sha256").items()) {
  INFO(name);
  CHECK(expected == digest(checkout() / name));
 }
 std::set<std::string> inventory;
 std::ifstream input(directory / "package-files.txt");
 for (std::string file; std::getline(input, file);) CHECK(inventory.insert(file).second);
 for (const auto& entry : fs::recursive_directory_iterator(directory)) {
  REQUIRE_FALSE(entry.is_symlink());
  if (entry.is_regular_file()) CHECK(inventory.erase(entry.path().lexically_relative(directory).string()) == 1);
 }
 CHECK(inventory.empty());
 const auto layout = read(directory / "storage-layout.json");
 CHECK(layout.at("schema") == 2);
 CHECK(layout.at("devices").empty());
 CHECK(layout.at("default_shards") == 0);
 CHECK(layout.at("test_budget_bytes") == 0);
 CHECK(layout.at("compile_contract").at("raw_target_admitted") == false);
 CHECK(lock.at("sources").at("linux-dmabuf").at("empty_patch") == fs::is_empty(directory / "patches/linux-file-dmabuf.patch"));
 const auto& camera = lock.at("producers").at("usb_vram");
 REQUIRE(camera.at("abi") == 2);
 for (const auto* source : {"usb/usb_vram.c", "usb/usb_vram_uapi.h"}) CHECK(lock.at("input_sha256").at(std::string("platform/gpu-dma/") + source) == digest(directory / source));
 CHECK(camera.at("source") == "usb");
 CHECK(camera.at("uapi") == "usb/usb_vram_uapi.h");
 const auto& producer = lock.at("producers").at("nvme_vram");
 REQUIRE(producer.at("abi") == 3);
 CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram.c") == digest(directory / "nvme/nvme_vram.c"));
 CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram_records.h") == digest(directory / "nvme/nvme_vram_records.h"));
 CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram_uapi.h") == digest(directory / producer.at("uapi").get<std::string>()));
 const auto payload = read("/usr/share/mmltk/nvidia-payload.json");
 CHECK(payload.at("manifest") == read(checkout() / "docker/nvidia-payload.json"));
 CHECK(payload.at("selection_sha256") == lock.at("input_sha256").at("docker/nvidia-payload.json"));
}
TEST_CASE("Raw admission requires a complete protected namespace and partition inventory", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"(
import runpy, sys, uuid
from pathlib import Path
root = Path(sys.argv[1])
check = runpy.run_path(root / "check")
protected = runpy.run_path(root / "admit-raw-target", init_globals=check)["check_protected"]
candidate = str(uuid.uuid4())
profile = dict(schema=2, default_shards=0, devices=[])
def verify():
    protected(profile, "selected", candidate)
refuses(verify, "incomplete protected storage profile")
for n in range(4):
    disk = dict(serial="storage" + str(n))
    profile["devices"].append(disk)
    refuses(verify, "incomplete protected storage profile")
    profile["default_shards"] += 1
    refuses(verify, "incomplete protected namespace")
    disk["protected_partuuids"] = [str(uuid.uuid4()), str(uuid.uuid4())]
    verify()
    refuses(lambda: protected(profile, disk["serial"], candidate), "protected namespace")
    for partition in disk["protected_partuuids"]:
        refuses(lambda: protected(profile, "selected", partition), "protected namespace")
disk["protected_partuuids"] = ["invalid"]
refuses(verify, "incomplete protected namespace")
)"),
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("an unfinished one-shot request disarms only the package trial", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", R"(
import json, runpy, sys
select = runpy.run_path(sys.argv[1])['recovery_selection']
stock = {'saved_entry': 'desktop'}
armed = dict(stock, next_entry='trial')
print(json.dumps([select(armed, 'trial'), select(stock, 'trial')]))
for bad in ({}, dict(stock, next_entry='other'), {'saved_entry':'trial'}):
    try:
        select(bad, 'trial')
    except RuntimeError:
        continue
    sys.exit(1)
)",
   (checkout() / "platform/gpu-dma/host/check").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
 CHECK(Json::parse(result.stdout_text) == Json::parse(R"([["desktop",true],["desktop",false]])"));
}
TEST_CASE("Ubuntu DMA source selection requires authenticated indexes and pinned DEBs", "[dma_package]") {
 const auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"PY(
import runpy, sys
from pathlib import Path
source = Path(sys.argv[1])
exec((source / "host/check").read_text())
lock = json.loads((source / "sources.lock.json").read_text())
pin = lock["ubuntu"]
version = lock["sources"]["exporter"]["version"]
with tempfile.TemporaryDirectory() as tmp:
    isolate_host_paths(tmp)
    authenticated = False
    def gpg(*args):
        assert args[:4] == ("gpgv", "--keyring", "/usr/share/keyrings/ubuntu-archive-keyring.gpg", "--output")
        require(authenticated, "untrusted release")
        shutil.copyfile(args[5], args[4])
    api = runpy.run_path(str(source / "prepare-ubuntu"), dict(run=gpg, digest=digest, require=require))
    cache = BASE / "ubuntu"
    cache.mkdir()
    release = cache / "InRelease"
    index = cache / "main.Packages"
    package = pin["modules"]
    name = package["package"] + "_" + package["version"] + "_amd64.deb"
    assert package["package"] == "linux-modules-" + pin["release"]
    assert pin["driver"]["version"].startswith(version + "-")
    paragraph = ("Package: " + package["package"] + "\nVersion: " + package["version"] +
                 "\nArchitecture: amd64\nSHA256: " + package["sha256"] + "\nFilename: pool/main/l/linux/" + name)
    select = api["package_path"]
    assert select(paragraph, package).name == name
    for changed in [paragraph.replace("amd64","arm64"), paragraph.replace(package["sha256"], "0"*64),
                    paragraph.replace("pool/main","pool/universe"), paragraph + "\n\n" + paragraph]:
        refuses(lambda: select(changed, package))
    index.write_text(paragraph)
    release.write_text("Origin: Ubuntu\nSuite: " + pin["suite"] + "\nVersion: " + pin["version"] +
                       "\nSHA256:\n " + digest(index) + " " + str(index.stat().st_size) + " main/binary-amd64/Packages\n")
    (cache / name).write_bytes(b"substituted archive")
    def attempt():
        with tempfile.TemporaryDirectory(dir=BASE) as work:
            api["prepare"](cache, Path(work), Path(work) / "stage", pin, version)
    refuses(attempt, "untrusted release")
    authenticated = True
    refuses(attempt, "changed Ubuntu package")
    index.write_text(paragraph + "\n\n")
    refuses(attempt, "changed Ubuntu archive index")
    release.write_text(release.read_text().replace(pin["suite"], "foreign"))
    refuses(attempt, "signed Ubuntu release differs")
)PY"),
   (checkout() / "platform/gpu-dma").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("Ubuntu GRUB preserves stock recovery through persistent DMA activation", "[dma_package]") {
 const auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"PY(
import sys, types
from pathlib import Path
source = Path(sys.argv[1])
for file in ("check", "verify", "install", "restore"):
    exec((source / "host" / file).read_text())
with tempfile.TemporaryDirectory() as tmp:
    isolate_host_paths(tmp)
    UBUNTU = True
    PREFIX = BASE / "package"
    BOOT_ROOT = BASE / "boot"
    TRIAL_ENTRY = BOOT_ROOT / "grub/custom.cfg"
    fields = {}
    lock = json.loads((source / "sources.lock.json").read_text())
    pin = lock["ubuntu"]
    release = pin["release"]
    OS_RELEASE = dict(ID="ubuntu", VERSION_ID=pin["version"])
    manifest = dict(release=lock["sources"]["linux-dmabuf"]["release"], boot_identity="b"*64,
                    modules={}, driver=dict(pci=["0000:43:00.0"]))
    root = "1"*8 + "-1234-5678-9012-" + "3"*12
    Path = isolated_path
    def put(path, value):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value)
        return path
    grub = put(TRIAL_ENTRY.parent / "grub.cfg", """if [ -s $prefix/grubenv ]; then
  set have_grubenv=true
  load_env
fi
if [ "${env_block}" ] ; then
  set env_block="(${root})${env_block}"
  export env_block
  load_env -f "${env_block}"
fi
if [ "${initrdfail}" = 2 ]; then
   set initrdfail=
elif [ "${initrdfail}" = 1 ]; then
   set next_entry="${prev_entry}"
   set prev_entry=
   save_env prev_entry
   if [ "${next_entry}" ]; then
      set initrdfail=2
   fi
fi
if [ "${next_entry}" ] ; then
   set default="${next_entry}"
   set next_entry=
   if [ "${env_block}" ] ; then
     save_env -f "${env_block}" next_entry
   else
     save_env next_entry
   fi
   set boot_once=true
else
   set default="0"
fi
menuentry 'Ubuntu' --class ubuntu --class gnu-linux --class gnu --class os $menuentry_id_option 'gnulinux-simple-ROOT' {
    recordfail
    load_video
    set gfxpayload=$linux_gfx_mode
    insmod gzio
    if [ x$grub_platform = xxen ]; then insmod xzio; insmod lzopio; fi
    insmod part_gpt
    insmod ext2
    search --no-floppy --fs-uuid --set=root ROOT
    linux /boot/vmlinuz-KERNEL root=UUID=ROOT ro  quiet splash crashkernel=2G-4G:320M,4G-:512M
    initrd /boot/initrd.img-KERNEL
}
if [ -f  ${config_directory}/custom.cfg ]; then
  source ${config_directory}/custom.cfg
elif [ -z "${config_directory}" -a -f  $prefix/custom.cfg ]; then
  source $prefix/custom.cfg
fi
""".replace("ROOT",root).replace("KERNEL",release))
    put(grub.parent / "grubenv", "#"*1024)
    defaults = put(Path("/etc/default/grub"), "GRUB_DEFAULT=0\n")
    put(Path("/etc/grub.d/41_custom"), "custom.cfg")
    kernel = put(BOOT_ROOT / ("vmlinuz-" + release), "stock kernel")
    image = put(BOOT_ROOT / ("initrd.img-" + release), "stock initramfs")
    config = put(BOOT_ROOT / ("config-" + release), "stock config")
    pin["config_sha256"] = digest(config)
    put(PREFIX / "sources.lock.json", json.dumps(lock))
    put(Path("/usr/lib/modules") / release / "modules.dep", "stock")
    put(Path("/sys/module/nvidia/version"), lock["sources"]["exporter"]["version"])
    Path("/var/log/journal").mkdir(parents=True)
    Path("/sys/class/iommu").mkdir(parents=True)
    for name in ("vmlinuz", "config", "System.map"):
        put(PREFIX / name, name)
    (PREFIX / "lib/modules" / manifest["release"]).mkdir(parents=True)
    trusted = lambda path: path.lstat()
    running = release
    os.uname = lambda: types.SimpleNamespace(machine="x86_64",release=running)
    os.sync = lambda: None
    shutil.which = lambda *args, **kwargs: True
    system = {"UUID":root, "SOURCE":"/dev/nvme1n1p2", "FSTYPE":"ext4", "TARGET":"/"}
    version = pin["modules"]["version"]
    def command(*args, **kwargs):
        if args[0] == "findmnt":
            return system[args[3]]
        if args[0] == "dpkg-query":
            if args[1] == "-S":
                return {str(kernel):"linux-image-" + release,str(config):pin["modules"]["package"]}[args[2]] + ": " + args[2]
            return "install ok installed\tamd64\t" + version
        if args[0] == "grub-editenv":
            assert args[1] == str(grub.parent / "grubenv")
            if args[2:] == ("list",):
                return "\n".join(k + "=" + v for k,v in fields.items())
            if args[2:] == ("set", "saved_entry=" + TRIAL):
                fields["saved_entry"] = TRIAL
                return ""
            if args[2:] == ("unset", "saved_entry"):
                fields.pop("saved_entry", None)
                return ""
            if args[2:] == ("unset", "next_entry"):
                fields.pop("next_entry", None)
                return ""
            raise AssertionError(args)
        elif args[0] == "systemctl":
            return "active"
        elif args[0] == "journalctl":
            return "Linux version fixture"
        else:
            assert args[0] in ("grub-probe", "grub-script-check"), args
        return ""
    run = command
    state = stock()
    assert state["entry"] == "0" and state["options"].startswith("root=UUID=" + root + " ro quiet")
    assert root_modules() == ("nvme","nvme_core","ext4")
    command_line = put(Path("/proc/cmdline"), "BOOT_IMAGE=/boot/vmlinuz-" + release + " " + state["options"])
    assert preflight() == state
    for key, changed in (("FSTYPE","btrfs"), ("SOURCE","/dev/dm-0"), ("TARGET","/boot"), ("UUID","0"*36)):
        original = system[key]
        system[key] = changed
        refuses(preflight)
        system[key] = original
    version = "foreign"
    refuses(preflight, "package changed")
    version = pin["modules"]["version"]
    for before, after in [('set default="0"','set default="1"'), ("save_env next_entry", "echo next_entry"),
                          ('load_env -f "${env_block}"', "load_env -f /foreign"),
                          ('set next_entry="${prev_entry}"', "set next_entry=1"),
                          ("source $prefix/custom.cfg", "source /foreign"), ("quiet", "quiet mitigations=off"),
                          ("initrd /boot/", "initrd /other/"), ("linux /boot/", "linux /other/")]:
        refuses(lambda: ubuntu_menu(grub.read_text().replace(before,after),release,root))
    for anchor, override in [('if [ "${next_entry}" ] ; then', "set next_entry=1"),
                             ("if [ -f  ${config_directory}", "set config_directory=/foreign"),
                             ("if [ -f  ${config_directory}", "set prefix=/foreign"),
                             ("if [ -f  ${config_directory}", "load_env -f /foreign")]:
        refuses(lambda: ubuntu_menu(grub.read_text().replace(anchor, override + "\n" + anchor),release,root))
    for key in ("next_entry","prev_saved_entry","env_block"):
        fields[key] = "foreign"
        refuses(preflight)
        fields.clear()
    fields["saved_entry"] = "mmltk-dma-local"
    assert preflight() == state
    fields.clear()
    TRIAL_ENTRY.write_text("foreign")
    refuses(preflight,"foreign Ubuntu")
    TRIAL_ENTRY.unlink()
    package = lambda: manifest
    build_initramfs = lambda path, *unused: path.write_text("initramfs")
    receipt("enrolling", application="application")
    installed = install()
    assert install()["stock"] == state and not fields
    assert all(digest(Path(path)) == sha for path, sha in state["files"].items())
    trial = TRIAL_ENTRY.read_text()
    assert "--id mmltk-dma" in trial and "nvidia-drm.peer_vidmem_target=0000:43:00.0" in trial
    assert trial.count("mitigations=off") == 1 and "gpu_unlock" not in trial
    assert 'if [ "${saved_entry}" = "mmltk-dma" ]' in trial
    assert all(path.name.startswith("mmltk-dma-") for path in boot_files(manifest["release"]))
    assert restore()["stock"] == state
    verify_files = lambda: manifest
    armed = arm("interrupted")
    assert fields == {"saved_entry":TRIAL} and ARMING.exists()
    fields["next_entry"] = "foreign"
    refuses(restore, "foreign Ubuntu")
    fields["next_entry"] = TRIAL
    TRIAL_ENTRY.write_text("changed")
    refuses(restore, "owned boot entry")
    assert fields["next_entry"] == TRIAL
    TRIAL_ENTRY.write_text(trial)
    preserve_crash_evidence = lambda: None
    recover()
    assert fields == {"saved_entry":TRIAL,"next_entry":TRIAL} and not ARMING.exists()
    assert read_receipt("recovery")["nonce"] == "interrupted"
    assert restore()["stock"] == state and not fields
    image.write_text("changed")
    refuses(lambda: arm("unsafe"), "artifacts changed")
    image.write_text("stock initramfs")
    assert not fields
    armed = arm("next")
    receipt("trial", nonce="next", **armed)
    ARMING.unlink()
    assert fields == {"saved_entry":TRIAL}
    BOOT = "new-boot"
    running = manifest["release"]
    manifest["files"] = {"kernel.notes":digest(put(Path("/sys/kernel/notes"), "kernel notes"))}
    put(Path("/proc/sys/kernel/tainted"), "0")
    actual = "BOOT_IMAGE=" + next(line.strip().split(" ",1)[1] for line in trial.splitlines() if line.strip().startswith("linux "))
    command_line.write_text(actual)
    assert verify_boot(manifest) == manifest["files"]["kernel.notes"]
    armed = arm("next")
    receipt("trial", nonce="next", **armed)
    ARMING.unlink()
    assert fields == {"saved_entry":TRIAL} and not armed["reboot_required"]
    receipt("active", nonce="next")
    verified = receipt("verify", trial="next")
    publish(LIVE / "verified.json", json.dumps(verified))
    assert inspection(True)["verified"]
    for unexpected in ("foreign", TRIAL):
        fields["next_entry"] = unexpected
        refuses(lambda: inspection(True), "foreign Ubuntu" if unexpected == "foreign" else "unexpected next-boot")
        assert fields == {"saved_entry":TRIAL,"next_entry":unexpected} and json.loads((LIVE / "verified.json").read_text()) == verified
    fields.pop("next_entry")
    for changed in (actual + " mitigations=off", actual.replace("43:00","01:00"), actual + " init=/bin/sh"):
        command_line.write_text(changed)
        refuses(lambda: verify_boot(manifest))
    command_line.write_text(actual)
    put(Path("/sys/class/iommu/ivhd0"), "active")
    refuses(lambda: verify_boot(manifest), "IOMMU")
)PY"),
   (checkout() / "platform/gpu-dma").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
void check_gpu_inventory(std::string_view body) {
 const auto script = isolated_host_script(R"PY(
import sys
from pathlib import Path
source = Path(sys.argv[1])
exec((source / "host/check").read_text())
with tempfile.TemporaryDirectory() as tmp:
    isolate_host_paths(tmp)
    Path = isolated_path
    # Resolve the verifier's default sysfs and procfs roots inside the fixture.
    exec((source / "host/verify").read_text())
    pci, driver = Path("/sys/bus/pci/devices"), Path("/proc/driver/nvidia/gpus")
    targets = ["0000:01:00.0", "0000:08:00.0"]
    PREFIX = BASE / "package"
    PREFIX.mkdir()
    OS_RELEASE = dict(ID="fedora")
    binding = PREFIX / "deployment.json"
    deployment = dict(platform="fedora", devices={key:dict(uuid="GPU-"+str(i), device="0x2203") for i,key in enumerate(targets)})
    binding.write_text(json.dumps(deployment))
    shutil.copyfile(source / "gpu-unlock.lock.json", PREFIX / "gpu-unlock.lock.json")
    manifest = dict(driver=dict(pci=targets), files={"deployment.json":digest(binding)}, sources={"deployment":digest(binding)})
    for index, target in enumerate(targets):
        (pci / target).mkdir(parents=True)
        (driver / target).mkdir(parents=True)
        (pci / target / "vendor").write_text("0x10de\n")
        (pci / target / "device").write_text("0x2203\n")
        (pci / target / "class").write_text("0x030000\n")
        (driver / target / "information").write_text("GPU UUID: GPU-" + str(index) + "\n")
)PY" + std::string(body));
 const auto result = mmltk::testsupport::run_subprocess_capture_output({"python3", "-I", "-c", script, (checkout() / "platform/gpu-dma").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("DMA exporter targets match physical GPUs before boot selection", "[dma_package]") {
 check_gpu_inventory(R"PY(
    assert verify_gpu_targets(manifest, pci, driver) == dict(zip(targets, ["GPU-0", "GPU-1"]))
    def refuses(candidate):
        try:
            verify_gpu_targets(candidate, pci, driver)
        except RuntimeError:
            return
        raise AssertionError("unmatched GPU inventory was accepted")
    refuses(dict(manifest,driver=dict(pci=targets + [targets[0]])))
    refuses(dict(manifest,driver=dict(pci=["0000:09:00.0"])))
    refuses(dict(manifest,unlock=dict(pci=targets[0],device="0x2783")))
    (pci / targets[0] / "device").write_text("0x2783\n")
    refuses(manifest)
    deployment["devices"][targets[0]]["device"] = "0x2783"
    binding.write_text(json.dumps(deployment))
    refuses(manifest)
    manifest["files"]["deployment.json"] = manifest["sources"]["deployment"] = digest(binding)
    refuses(manifest)
    manifest["unlock"] = json.loads((PREFIX / "gpu-unlock.lock.json").read_text())["sources"]["gpu-unlock-ada"]
    assert verify_gpu_targets(manifest, pci, driver)[targets[0]] == "GPU-0"
    (pci / targets[1] / "vendor").write_text("0x144d\n")
    (pci / targets[1] / "class").write_text("0x010802\n")
    refuses(manifest)
    (pci / targets[1] / "vendor").write_text("0x10de\n")
    (pci / targets[1] / "class").write_text("0x030200\n")
    information = driver / targets[1] / "information"
    information.write_text("GPU UUID: GPU-0\n")
    refuses(manifest)
    information.unlink()
    refuses(manifest)
    for name, value in (('/sys/kernel/notes', 'notes'), ('/proc/cmdline', 'mitigations=off'), ('/proc/sys/kernel/tainted', '4096')):
        path = Path(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value)
    manifest = dict(release=os.uname().release, modules={}, driver=dict(pci=targets),
                    boot_identity='a'*64, files={'kernel.notes':digest(Path('/sys/kernel/notes'))})
    IDENTITY = 'b'*64
    trial_boot = lambda *args: True
    selection = lambda: {}
    message = 'Linux version fixture'
    commands = []
    def command(*args, **kwargs):
        commands.append(args)
        return 'active' if args[0] == 'systemctl' else message
    run = command
    assert verify_boot(manifest) == manifest['files']['kernel.notes']
    for message in ('NVRM: Xid (PCI:0000:01:00): 79, GPU has fallen off the bus.',
                    'NVRM: Xid (PCI:0000:08:00): 154, GPU recovery action changed from 0x0 (None) to 0x1 (PF FLR)'):
        try:
            verify_boot(manifest)
        except RuntimeError as error:
            assert message in str(error)
        else:
            raise AssertionError('lost GPU was accepted with an active desktop and no kernel taint')
    journal = next(args for args in commands if args[0] == 'journalctl')
    assert '--boot=' + BOOT.replace('-', '') in journal and '--dmesg' in journal and '--lines=1' in journal
    pattern = next(arg.removeprefix('--grep=') for arg in journal if arg.startswith('--grep='))
    assert not re.search(pattern, 'NVRM: Xid (PCI:0000:09:00): 79, unrelated GPU')
    assert not re.search(pattern, 'NVRM: Xid (PCI:0000:01:00): 45, channel cleanup')
    target = targets[0]
    directory = Path('/sys/module/gpu_unlock')
    for name, value in (('notes/.note.gnu.build-id', 'unlock-note'), ('version', '1.1.1'), ('taint', 'O'),
                        ('parameters/targets', target), ('parameters/ad104_experimental', 'Y')):
        path = directory / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value)
    manifest['unlock'] = dict(pci=target, parameter='ad104_experimental', version='1.1.1',
                              note=digest(directory / 'notes/.note.gnu.build-id'))
    Path('/proc/cmdline').write_text('mitigations=off gpu_unlock.targets=' + target + ' gpu_unlock.ad104_experimental=1')
    def command(*args, **kwargs):
        if args[0] == 'systemctl':
            return 'active'
        return 'Linux version fixture' if '--lines=1' in args else message
    run = command
    message = 'pci ' + target + ': gpu_unlock: unlocked'
    assert verify_boot(manifest) == manifest['files']['kernel.notes']
    for message in ('pci ' + target + ': gpu_unlock: unlock failed (-5)',
                    'pci 0000:09:00.0: gpu_unlock: unlocked'):
        try:
            verify_boot(manifest)
        except RuntimeError as error:
            assert 'did not complete' in str(error)
        else:
            raise AssertionError('GPU unlock accepted without the exact successful transaction')
)PY");
}
TEST_CASE("DMA transactions recover only their own files, replies and boot", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"(
import sys, socket
from pathlib import Path
for file in ("check", "verify", "restore"):
    exec((Path(sys.argv[1]) / file).read_text())
with tempfile.TemporaryDirectory() as tmp:
    isolate_host_paths(tmp)
    TRIAL_ENTRY = BASE / "entry"
    # Isolated suite directory may belong to the container's non-root user.
    original = trusted
    def trusted(path):
        if os.getuid():
            assert path.is_relative_to(BASE) and not path.is_symlink()
            return path.lstat()
        return original(path)
    manifest = {"release":"stock","files":{"kernel.notes":"one"}}
    IDENTITY = 'a'*64
    assert boot_identity(manifest) == IDENTITY
    assert boot_identity(dict(manifest, boot_identity='b'*64)) == 'b'*64
    refuses(lambda: boot_identity(dict(manifest, boot_identity='invalid')))
    command_line = BASE / 'cmdline'
    original_path = Path
    Path = lambda path: command_line if path == '/proc/cmdline' else original_path(path)
    command_line.write_text('root=UUID=test')
    assert not trial_boot() and not trial_boot(IDENTITY)
    command_line.write_text('root=UUID=test mmltk_dma=' + IDENTITY)
    assert trial_boot() and trial_boot(IDENTITY) and not trial_boot('b'*64)
    command_line.write_text('mmltk_dma=' + IDENTITY + ' mmltk_dma=' + IDENTITY)
    assert trial_boot() and not trial_boot(IDENTITY)
    Path = original_path
    refuses(lambda: baseline(manifest, "two", False))
    refuses(lambda: baseline(manifest, "one", True))
    baseline(manifest, "one", False)
    note = BASE / "nvme_vram/notes/.note.gnu.build-id"
    producer = {"abi": 3, "note": hashlib.sha256(b"expected").hexdigest()}
    def loaded():
        return verified_producer("nvme_vram", producer, BASE)
    assert loaded() is None
    note.parent.mkdir(parents=True)
    note.write_bytes(b"expected")
    version = note.parent.parent / "version"
    taint = note.parent.parent / "taint"
    version.write_text("3")
    taint.write_text("O")
    commands = []
    run = lambda *args, **kwargs: commands.append(args)
    assert loaded() == producer
    assert verified_producer("nvme_vram", producer, BASE, activate=True) == producer
    assert not commands
    for path, substituted in ((note,b"other"), (version,b"2"), (taint,b"OE")):
        original_bytes = path.read_bytes()
        path.write_bytes(substituted)
        assert loaded() is None
        refuses(lambda: verified_producer("nvme_vram", producer, BASE, activate=True))
        assert not commands
        baseline(manifest, "one", False)
        path.write_bytes(original_bytes)
    shutil.rmtree(note.parent.parent)
    assert loaded() is None and not commands
    def load_producer(*args, **kwargs):
        assert args == ("modprobe", "--ignore-install", "nvme_vram")
        commands.append(args)
        note.parent.mkdir(parents=True)
        note.write_bytes(b"expected")
        version.write_text("3")
        taint.write_text("O")
    run = load_producer
    assert verified_producer("nvme_vram", producer, BASE, activate=True) == producer
    assert len(commands) == 1
    assert loaded() == producer
    assert verified_producer("nvme_vram", producer, BASE, activate=True) == producer
    assert len(commands) == 1
    shutil.rmtree(note.parent.parent)
    def failed_load(*args, **kwargs):
        raise RuntimeError("controlled producer load failure")
    run = failed_load
    refuses(lambda: verified_producer("nvme_vram", producer, BASE, activate=True), "controlled producer load failure")
    assert loaded() is None
    PREFIX = BASE / "package"
    PREFIX.mkdir()
    lock = json.loads((Path(sys.argv[1]).parent / "sources.lock.json").read_text())
    assert list(lock["optional_service_dropin"]) == ["/usr/lib/systemd/system/service.d/10-timeout-abort.conf"]
    vendor = BASE / "10-timeout-abort.conf"
    vendor.write_text("[Service]\nTimeoutStopFailureMode=abort\n")
    lock["optional_service_dropin"] = {str(vendor):digest(vendor)}
    (PREFIX / "sources.lock.json").write_text(json.dumps(lock))
    unit = BASE / "recovery.service"
    source = PREFIX / unit.name
    source.write_text("[Service]\nType=oneshot\n")
    unit.write_bytes(source.read_bytes())
    rule = BASE / "70-mmltk-capture.rules"
    rule_source = PREFIX / "host" / rule.name
    rule_source.parent.mkdir()
    rule_source.write_bytes((Path(sys.argv[1]).parent / "host" / rule.name).read_bytes())
    rule.write_bytes(rule_source.read_bytes())
    (PREFIX / "systemd").mkdir()
    assert services(PREFIX)[Path("/etc/udev/rules.d") / rule.name] == rule_source
    services = lambda prefix: {unit:source, rule:rule_source}
    properties = {"FragmentPath":str(unit), "DropInPaths":""}
    def systemctl(*args):
        assert args[:3] == ("systemctl","show","-p")
        return properties[args[3]]
    run = systemctl
    operative(active=False)
    rule.write_text("changed\n")
    refuses(lambda: operative(active=False), "changed service or policy")
    rule.write_bytes(rule_source.read_bytes())
    commands = []
    run = lambda *args, **kwargs: commands.append(args)
    refresh_capture_access()
    assert commands == [("udevadm", "control", "--reload-rules")] + [
        ("udevadm", "trigger", "--action=change", "--subsystem-match=usb",
         "--attr-match=idVendor=0fd9", "--attr-match=idProduct=" + product, "--settle")
        for product in ("009b", "009c", "009d")]
    run = systemctl
    properties["DropInPaths"] = str(vendor)
    operative(active=False)
    vendor.write_text("[Service]\nTimeoutStopFailureMode=kill\n")
    refuses(lambda: operative(active=False), "changed service override")
    properties["DropInPaths"] = str(BASE / "foreign.conf")
    refuses(lambda: operative(active=False), "unreviewed service overrides")
    properties["FragmentPath"] = str(source)
    refuses(lambda: operative(active=False), "unexpected service override")

    BOOT_ROOT = BASE / "boot"
    MACHINE_ID = BASE / "machine-id"
    MACHINE_ID.write_text("a"*32)
    BLS = BOOT_ROOT / "loader/entries"
    BLS.mkdir(parents=True)
    release = "7.3.6-200.fc44.x86_64"
    saved = MACHINE_ID.read_text() + "-" + release
    fields = {"saved_entry":saved}
    selection = lambda: fields.copy()
    bls = BLS / (saved + ".conf")
    for name in ("vmlinuz-" + release, "initramfs-" + release + ".img"):
        (BOOT_ROOT / name).write_text(name)
    stock_text = (f"version {release}\nlinux /vmlinuz-{release}\n"
                  f"initrd /initramfs-{release}.img $tuned_initrd\n"
                  "options root=UUID=abc ro rootflags=subvol=root quiet $tuned_params\n")
    bls.write_text(stock_text)
    stock_package = lambda value: ("0", value["release"].split("-")[0], "200.fc44")
    state = stock()
    assert state["options"] == "root=UUID=abc ro rootflags=subvol=root quiet"
    assert len(state["files"]) == 3 and state["files"][str(bls)] == digest(bls)
    fields.update(tuned_params="", tuned_initrd="")
    assert stock() == state
    for key in ("tuned_initrd","tuned_params"):
        fields[key] = "/foreign"
        refuses(stock, "unsupported nonempty")
        fields[key] = ""
    fields["saved_entry"] = saved + "-storage-recovery"
    assert stock() == state
    refuses(lambda: stock_entry(fields["saved_entry"]), "ordinary Fedora stock release")
    fields["saved_entry"] = saved
    for value in ("$unknown","optimize_storage_recovery=1","optimize_dma_test=1","gpu_unlock.targets=1"):
        bls.write_text(stock_text.replace("$tuned_params", value))
        refuses(stock)
    bls.write_text(stock_text.replace("$tuned_initrd","/second.img"))
    refuses(stock,"matching stock image")
    bls.write_text(stock_text)
    assert stock() == state
    trial_boot = lambda *unused: False
    TRIAL_ENTRY.touch()
    refuses(lambda: transaction("install-started", [TRIAL_ENTRY], stock=state))
    TRIAL_ENTRY.unlink()
    record = transaction("install-started", [TRIAL_ENTRY], stock=state)
    refuses(lambda: inspection(True), "partial installation")
    place(record, TRIAL_ENTRY, lambda path: path.write_text("trial"))
    retry = transaction("install-started", [TRIAL_ENTRY], stock=state)
    place(retry, TRIAL_ENTRY, lambda _: sys.exit(1))
    assert restore()["stock"] == state
    owned = record["owned"][str(TRIAL_ENTRY)]
    receipt("install",stock=state,files={str(TRIAL_ENTRY):owned["sha256"]})
    def pending(nonce):
        receipt("trial-pending",nonce=nonce,entry=owned,stock=state)
        receipt("arming",nonce=nonce)
        fields["next_entry"] = TRIAL
    receipt("enrolling")
    check_files, real_preflight = verify_files, preflight
    preflight = lambda armed: state
    verify_files = lambda: None
    checked = inspection(True)
    assert checked["installed"] and checked["reboot_required"] and not checked["trial"] and not checked["armed"]
    verify_files, preflight = check_files, real_preflight
    pending("failed-arm")
    original_entry = BASE / "owned"
    TRIAL_ENTRY.rename(original_entry)
    TRIAL_ENTRY.write_text("foreign")
    refuses(lambda: transaction("install-started", [TRIAL_ENTRY], stock=state))
    refuses(restore_selection, "foreign DMA entry file")
    assert fields["next_entry"] == TRIAL and ARMING.exists()
    TRIAL_ENTRY.unlink()
    original_entry.rename(TRIAL_ENTRY)
    args = state["options"].split()
    refuses(lambda: running_stock(state,release,args+["optimize_dma_test=1"]))
    refuses(lambda: running_stock(state,"other",args))
    running_stock(state,release,args)
    a,b = socket.socketpair(type=socket.SOCK_SEQPACKET)
    command_owner = run
    def denied(*command, seconds):
        assert command == ("pkcheck", "--action-id", "org.mmltk.dma.modify", "--process",
                           "12,345,6789", "--allow-user-interaction") and seconds == 90
        raise RuntimeError("host authorization denied")
    run = denied
    for operation in ("install", "restore", "capture"):
        assert not authorize(b, {"action":operation}, 12, 6789, 345)
        assert json.loads(a.recv(1024)) == dict(action=operation, ok=False, denied=True, error="host authorization denied")
    run = command_owner
    a.send(b'{}')
    refuses(lambda: acknowledge(b,{},lambda: False))
    a.send(b'{}')
    refuses(lambda: acknowledge(b,{"nonce":"other"},lambda: True))
    a.close()
    refuses(lambda: acknowledge(b,{},lambda: True))
    def command(*args, **kwargs):
        assert args[0] == "journalctl", args
        return "journal"
    run = command
    preserve_crash_evidence = lambda: None
    before = fields.copy()
    for outcome in ("timeout", "running", "failed"):
        receipt("fixture", trial="trial", outcome=outcome)
        failed(outcome)
        assert read_receipt("recovery")["reason"] == outcome
        assert fields == before and not ARMING.exists() and not (BASE/"closed.json").exists()
    assert list((BASE/"receipts"/BOOT).glob("*-kernel-0.txt"))
    fields.pop("next_entry")

    pending("trial")
    receipt("trial",nonce="trial",stock=state,reboot_required=True)
    ARMING.unlink()
    preflight = lambda armed: state
    verify_files = lambda: None
    checked = inspection(True)
    assert checked["armed"] and checked["reboot_required"] and not checked["verified"]
    verify_files, preflight = check_files, real_preflight
    fields.pop("next_entry")
    BOOT = "booted-trial"
    trial_boot = lambda *unused: True
    receipt("active",nonce="trial")
    assert current_trial()["nonce"] == "trial"
    verify_files = lambda: None
    checked = inspection(True)
    assert checked["trial"] and not checked["reboot_required"] and not checked["verified"]
    verify_files = check_files
    request = dict(action="verify",nonce="request",boot=BOOT,package=IDENTITY,v=2,session="",selection="")
    receipt("checking",operation="verify",nonce="request",trial="trial")
    staged = prepare_receipt("verify",trial="trial",desktop=True)
    live = LIVE/"verified.json"
    assert not live.exists() and not (BASE/"verify.json").exists()
    a,b = socket.socketpair(type=socket.SOCK_SEQPACKET)
    a.close()
    refuses(lambda: confirm_result(b,request,lambda: True,staged),"lost authorized peer")
    assert not live.exists() and not (BASE/"verify.json").exists()
    a,b = socket.socketpair(type=socket.SOCK_SEQPACKET)
    a.send(json.dumps(dict(request,nonce="foreign")).encode())
    refuses(lambda: confirm_result(b,request,lambda: True,staged),"mismatched setup")
    assert not live.exists()
    a.send(json.dumps(request).encode())
    confirm_result(b,request,lambda: True,staged)
    assert json.loads(live.read_text()) == read_receipt("verify") == staged
    CHECKING.unlink()
    assert verified_trial() == "trial"
    check_files = verify_files
    verify_files = lambda: None
    receipt("enrolling")
    checked = inspection(True)
    assert checked["verified"] and checked["installed"] and not checked["qualified"]
    assert not checked["application_enrolled"]
    receipt("active", nonce="different")
    refuses(lambda: inspection(True), "stale live verification")
    receipt("active", nonce="trial")
    verify_files = check_files
    # The setup protocol cannot publish a capture route from boot verification.
    refuses(lambda: application_identity(os.getpid(), staged), "reviewed native browser host")
    assert not (LIVE/"desktop.json").exists() and not (LIVE/"usb.json").exists()
    receipt("enrolling", application="1"*64)
    refuses(lambda: application_identity(os.getpid(), staged))
    # Exercise the actual receipt, confirmation and recovery functions in
    # temporary custody. Only the physical host inventory is substituted.
    verify_operation, identify = verify, application_identity
    verify = lambda prior: prior
    application_identity = lambda pid, current: ("1"*64, "2"*64)
    staged.update(selection="selected",driver="driver",unlock=False,devices={"pci":dict(uuid="gpu",bar_start=1,bar_bytes=2,domain="none")},
                  producers={"usb_vram":dict(note="usb",uapi="abi")})
    commit_receipt(staged)
    publish(live,json.dumps(staged))
    def capture_request(route):
        return dict(action="capture",nonce=str(uuid.uuid4()),boot=BOOT,package=IDENTITY,
                    v=2,session="session",selection="selected",route=route)
    def physical(route):
        identity = dict(package=IDENTITY,boot=BOOT,trial="trial",route=route,application="1"*64,runtime="2"*64,
                        gpu_uuid="gpu",pci="pci",producer="usb/abi" if route=="Usb" else "driver",topology="pci:1:2:none",
                        consumers="native",negotiated_format="1080p120",graphics_session="session",unlock=False)
        return dict(identity=identity,installed=True,physical_transfer=True,visible=True,final_release=True,exact_result=True,
                    all_consumers=True,fixture_only=False,explicit_raw_authority=False,unlock_boot_verified=False)
    def start_capture(route):
        record = capture_request(route)
        claim_request(record,12,1000,456)
        refuses(lambda: claim_request(record,12,1000,456),"replayed")
        return record,begin_capture(record,12,1000,456)
    for route in ("Desktop","Usb"):
        record,intent = start_capture(route)
        proof,marker = capture_paths(route)
        assert marker.exists() and not proof.exists()
        data = physical(route)
        assert check_capture(record,data,12)==proof
        a,b = socket.socketpair(type=socket.SOCK_SEQPACKET)
        a.send(json.dumps(record).encode())
        confirm_result(b,record,lambda: True,dict(evidence=data))
        a.send(json.dumps(record).encode())
        complete_capture(b,record,lambda: True,intent,data,12)
        assert json.loads(a.recv(1024))["complete"] and not marker.exists()
        assert json.loads(proof.read_text())==dict(nonce=record["nonce"],evidence=data)
        a.close()
        b.close()
    independent = (LIVE/"desktop.json").read_bytes()
    record,intent = start_capture("Usb")
    proof,marker = capture_paths("Usb")
    assert not proof.exists() and marker.exists()
    data = physical("Usb")
    for field in ("application","runtime","boot","graphics_session","producer","gpu_uuid","topology"):
        changed = dict(data,identity=dict(data["identity"], **{field:"changed"}))
        refuses(lambda: check_capture(record,changed,12))
    refuses(lambda: check_capture(record,dict(data,fixture_only=True),12))
    recover_capture()
    assert not marker.exists() and not proof.exists()
    for fault in ("before-write","after-write","lost-completion","changed-peer"):
        record,intent = start_capture("Usb")
        if fault=="after-write":
            publish(proof,json.dumps(dict(nonce=record["nonce"],evidence=data)))
        if fault in ("lost-completion","changed-peer"):
            a,b = socket.socketpair(type=socket.SOCK_SEQPACKET)
            if fault=="lost-completion":
                a.shutdown(socket.SHUT_WR)
                refuses(lambda: complete_capture(b,record,lambda: True,intent,data,12),"lost authorized peer")
                assert json.loads(a.recv(1024))["complete"] and proof.exists()
            else:
                refuses(lambda: complete_capture(b,record,lambda: False,intent,data,12),"capture request changed")
            a.close()
            b.close()
        assert marker.exists()
        recover_capture()
        assert not marker.exists() and not proof.exists() and (LIVE/"desktop.json").read_bytes()==independent
        assert verified_trial()=="trial"
    verify,application_identity = verify_operation,identify
    for route in ("desktop", "usb"):
        publish(LIVE/(route+".json"), "{}")
    revoke()
    assert not (LIVE/"desktop.json").exists() and not (LIVE/"usb.json").exists()
    BOOT = "returned"
    refuses(current_trial,"stale DMA activation")
    trial_boot = lambda *unused: False
    health = lambda: None
    check_boot = running_stock
    running_stock = lambda observed, *unused: check_boot(observed, release, args)
    recover()
    returned = read_receipt("returned")
    assert "direct_root_pid" not in returned and returned["stock"] == state
    assert not live.exists() and not read_receipt("boot-health")["dma_boot"]
    assert fields["saved_entry"] == saved and not fields.get("next_entry")
    assert list((BASE/"receipts"/BOOT).glob("*-kernel--1.txt"))
    preflight = lambda armed: state
    verify_files = lambda: None
    checked = inspection(True)
    assert not checked["restored"]
    trial_boot = lambda *unused: True
    assert restore()["reboot_required"] and inspection(True)["reboot_required"]
)"),
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("DMA live verification binds the observed GPU topology to the reviewed deployment", "[dma_package]") {
 check_gpu_inventory(R"PY(
    import socket
    shutil.copyfile(source / "sources.lock.json", PREFIX / "sources.lock.json")
    lock = json.loads((PREFIX / "sources.lock.json").read_text())
    manifest.update(release="trial", modules={}, producers={}, selection="selected")
    manifest["driver"]["version"] = lock["sources"]["exporter"]["version"]
    manifest["files"]["io_uring.h"] = digest(source / "uapi/linux/io_uring.h")
    for name, spec in lock["producers"].items():
        uapi = digest(source / spec["uapi"])
        manifest["files"][spec["uapi"]] = uapi
        manifest["producers"][name] = dict(abi=spec["abi"], uapi=uapi, note=hashlib.sha256(name.encode()).hexdigest())
    package_integrity = lambda: manifest
    operative = lambda active: None
    verify_installed_module = lambda *args: None
    stock = lambda: {}
    receipt("install-started", paths=[])
    receipt("install", stock=stock(), files={})
    current_trial = lambda: dict(nonce="trial")
    health = lambda: None
    modules = Path("/sys/module")
    (modules / "nvidia_uvm").mkdir(parents=True)
    parameters = modules / "nvidia_drm/parameters"
    publish(parameters / "peer_vidmem_dmabuf", "Y")
    publish(parameters / "peer_vidmem_target", ",".join(targets))
    (pci / targets[0] / "resource").write_text("0 0 0\n100000000 1ffffffff 0\n")
    (pci / targets[1] / "resource").write_text("0 0 0\n200000000 27fffffff 0\n")
    domain = pci / targets[1] / "iommu_group/type"
    publish(domain, "identity")
    loaded = []
    def run(command, option, name):
        assert (command, option) == ("modprobe", "--ignore-install")
        loaded.append(name)
        publish(modules / name / "notes/.note.gnu.build-id", name)
        publish(modules / name / "version", str(lock["producers"][name]["abi"]))
        publish(modules / name / "taint", "O")

    information = driver / targets[1] / "information"
    reviewed = information.read_text()
    def verify_boot(checked):
        assert checked == manifest
        information.write_text("GPU UUID: GPU-2\n")
        return "notes"
    live = LIVE / "verified.json"
    assert verify_files() == manifest
    refuses(verify, "changed or ambiguous physical GPU identity")
    assert not loaded and not live.exists() and not (BASE / "verify.json").exists()
    assert not list((BASE / "receipts" / BOOT).glob("*-verify.json"))
    refuses(verify_files, "changed or ambiguous physical GPU identity")
    information.write_text(reviewed)
    verify_boot = lambda checked: "notes"
    staged = verify()
    assert staged["devices"] == {
        targets[0]:dict(uuid="GPU-0", bar_start=0x100000000, bar_bytes=0x100000000, domain="none"),
        targets[1]:dict(uuid="GPU-1", bar_start=0x200000000, bar_bytes=0x80000000, domain="identity")}
    assert staged["producers"] == manifest["producers"] and sorted(loaded) == sorted(manifest["producers"])
    assert not live.exists() and not (BASE / "verify.json").exists()
    request = dict(action="verify", nonce="request", boot=BOOT, package=IDENTITY, v=2, session="", selection="")
    receipt("checking", operation="verify", nonce=request["nonce"], trial=staged["trial"])
    sender, receiver = socket.socketpair(type=socket.SOCK_SEQPACKET)
    with sender, receiver:
        sender.send(json.dumps(request).encode())
        confirm_result(receiver, request, lambda: True, staged)
    CHECKING.unlink()
    assert verified_trial() == staged["trial"]
    previous = read_receipt("verify")
    loaded.clear()
    assert verify(previous)["devices"] == staged["devices"]
    domain.write_text("none")
    refuses(lambda: verify(previous), "live verification changed: devices")
    domain.write_text("DMA")
    refuses(lambda: verify(previous), "unverified translated IOMMU path")
    domain.write_text("identity")
    shutil.rmtree(modules / "usb_vram")
    refuses(lambda: verify(previous), "live verification changed: producers")
    assert not loaded and json.loads(live.read_text()) == previous == staged
)PY");
}
TEST_CASE("kernel maintenance selects complete stock entries and persists recoverable boot ownership", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"(
import sys
from pathlib import Path
for file in ("check", "verify", "install", "restore"):
    exec((Path(sys.argv[1]) / file).read_text())
with tempfile.TemporaryDirectory() as tmp:
    isolate_host_paths(tmp)
    BOOT_ROOT = BASE / "boot"
    BLS = BOOT_ROOT / "loader/entries"
    BLS.mkdir(parents=True)
    MACHINE_ID = BASE / "machine-id"
    MACHINE_ID.write_text("b" * 32)
    TRIAL_ENTRY = BLS / (TRIAL + ".conf")
    trusted = lambda path: path.lstat()
    stock_package = lambda value: ("0", value["release"].split("-")[0], "200.fc44")
    fields = {"saved_entry":TRIAL}
    selection = lambda: fields.copy()
    def ordinary(version):
        release = version + "-200.fc44.x86_64"
        entry = MACHINE_ID.read_text() + "-" + release
        (BLS / (entry + ".conf")).write_text(f"version {release}\nlinux /vmlinuz-{release}\ninitrd /initramfs-{release}.img\noptions root=UUID=test ro rootflags=subvol=root\n")
        for name in ("vmlinuz-" + release, "initramfs-" + release + ".img"):
            (BOOT_ROOT / name).write_text(name)
        return stock_entry(entry)
    older, newer = ordinary("7.3.9"), ordinary("7.3.10")
    assert latest_stock()[0] == newer
    broken = ordinary("7.3.11")
    (BOOT_ROOT / ("initramfs-" + broken["release"] + ".img")).unlink()
    (BLS / (newer["entry"] + "-dma-test.conf")).write_text("diagnostic")
    selected, rejected = latest_stock()
    assert selected == newer and len(rejected) == 2
    fixture = BASE / "install-fixture"
    fixture.mkdir()
    scope = {}
    for file in ("check", "verify", "install"):
        exec((Path(sys.argv[1]) / file).read_text(), scope)
    actual_path = Path
    def fixture_path(value):
        path = actual_path(value)
        return fixture / str(path).lstrip('/') if path.is_absolute() and path.parts[1] in ('boot', 'usr', 'var', 'etc') else path
    manifest = dict(release="7.3.10-mmltk-test", boot_identity="c"*64,
                    driver=dict(pci=["0000:01:00.0", "0000:08:00.0"]))
    prefix, records, boot = fixture / 'package', fixture / 'records', fixture / 'boot'
    for path in (prefix, records, boot, fixture / 'usr/lib/modules'):
        path.mkdir(parents=True, exist_ok=True)
    (prefix / 'lib/modules' / manifest['release']).mkdir(parents=True)
    for name in ('vmlinuz', 'config', 'System.map'):
        (prefix / name).write_text(name)
    scope.update(Path=fixture_path, BASE=records, PREFIX=prefix, BOOT_ROOT=boot, UBUNTU=False,
                 TRIAL_ENTRY=boot / 'mmltk-dma.conf', IDENTITY='d'*64,
                 preflight=lambda: newer, package=lambda: manifest, stock=lambda: newer,
                 verify_gpu_targets=lambda value: None, selection=lambda: {},
                 trusted=lambda path: path.lstat(), run=lambda *args, **kwargs: '',
                 build_initramfs=lambda path, *args: path.write_text('initramfs'))
    installed = scope['install']()
    entry = scope['TRIAL_ENTRY'].read_text()
    options = next(line.removeprefix('options ') for line in entry.splitlines() if line.startswith('options ')).split()
    assert all(option in options for option in newer['options'].split())
    assert 'mmltk_dma=' + manifest['boot_identity'] in options
    assert 'nvidia-drm.peer_vidmem_dmabuf=1' in options
    assert 'nvidia-drm.peer_vidmem_target=0000:01:00.0,0000:08:00.0' in options
    assert 'oops=panic' in options and 'panic=30' in options, options
    assert options.count('mitigations=off') == 1 and not any(word.startswith('gpu_unlock.') for word in options)
    assert not any(option.startswith('panic_on_oops=') for option in options)
    assert installed['reboot_required']
    TRIAL_ENTRY.write_text("candidate")
    receipt("install-started",stock=newer,paths=[str(TRIAL_ENTRY)],owned={str(TRIAL_ENTRY):fingerprint(TRIAL_ENTRY)})
    verify_files = lambda: dict(release=newer['release'])
    trial_boot = lambda *unused: False
    def command(*args, **kwargs):
        assert args[0] == "grub2-set-default"
        fields["saved_entry"] = args[1]
        return ""
    run = command
    activate_default(older)
    nonce = read_receipt("default")["nonce"]
    assert fields["saved_entry"] == TRIAL and not (BASE / "default-pending.json").exists()
    assert not (LIVE / "verified.json").exists()
    trial_boot = lambda *unused: True
    BOOT = "first-custom-boot"
    assert current_trial()["nonce"] == nonce and read_receipt("active")["boot"] == BOOT
    publish(LIVE / "verified.json", "{}")
    BOOT = "second-custom-boot"
    assert current_trial()["nonce"] == nonce and read_receipt("active")["boot"] == BOOT
    assert not (LIVE / "verified.json").exists()
    verify_boot = lambda manifest: None
    recover()
    failed("device unavailable")
    assert fields["saved_entry"] == TRIAL and not (BASE / "closed.json").exists()
    assert read_receipt("boot-health")["runtime_qualified"] is False
    assert not (BASE / "verify.json").exists() and fields["saved_entry"] == TRIAL
    fields["next_entry"] = "foreign"
    try:
        restore_selection()
    except RuntimeError:
        pass
    else:
        raise AssertionError("foreign one-shot was overwritten")
    assert fields["next_entry"] == "foreign"
    fields.pop("next_entry")
    assert restore_selection() == older and fields["saved_entry"] == older["entry"]
    (BASE / "default.json").unlink()
    def fail_selection(*args, **kwargs):
        if args == ("grub2-set-default", TRIAL):
            raise RuntimeError("controlled default failure")
        return command(*args, **kwargs)
    run = fail_selection
    try:
        activate_default(older)
    except RuntimeError as error:
        assert "controlled default failure" in str(error)
    else:
        raise AssertionError("failed activation was accepted")
    assert fields["saved_entry"] == older["entry"] and (BASE / "default-pending.json").exists()
)"),
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("kernel maintenance retains two boot choices and recovers interrupted copies", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", R"(
import hashlib, json, os, runpy, sys, tempfile
from pathlib import Path
scope = runpy.run_path(str(Path(sys.argv[1]) / "upgrade"))
state = scope["prune_boot"].__globals__
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    boot = base / "boot"
    bls = boot / "loader/entries"
    bls.mkdir(parents=True)
    machine = base / "machine-id"
    machine.write_text("c" * 32)
    state.update(BASE=base / "state", MAINTENANCE=base / "state/maintenance", BOOT_ROOT=boot, UBUNTU=False,
                 BLS=bls, MACHINE_ID=machine, TRIAL_ENTRY=bls / "mmltk-dma.conf")
    state["trusted"] = lambda path: path.lstat()
    stable = "7.3.9-200.fc44.x86_64"
    candidate = "7.3.9-200.fc44.mmltk.test.x86_64"
    entry = machine.read_text() + "-" + stable
    state["selection"] = lambda: dict(saved_entry=entry)
    (bls / (entry + ".conf")).write_text("stable")
    (bls / "mmltk-dma.conf").write_text("version " + candidate + "\n")
    obsolete = [boot / "vmlinuz-7.3.6-200.fc44.x86_64", boot / "initramfs-0-rescue-test.img",
                boot / "tmpabcdefgh", bls / (machine.read_text() + "-0-rescue.conf")]
    for path in obsolete:
        path.write_bytes(path.name.encode())
    for release in (stable, candidate):
        (boot / ("vmlinuz-" + release)).write_text(release)
    (boot / "notes.txt").write_text("retained")
    state["selection"] = lambda: dict(saved_entry="foreign")
    try:
        state["prune_boot"](dict(release=stable, entry=entry))
        raise AssertionError("pruned an unrecognized selection")
    except RuntimeError as error:
        assert "selected boot entry" in str(error) and all(path.exists() for path in obsolete)
    state["selection"] = lambda: dict(saved_entry=entry)
    archived = state["prune_boot"](dict(release=stable, entry=entry))
    assert len(archived) == len(obsolete) and all(not path.exists() for path in obsolete)
    assert {path.stem for path in bls.glob("*.conf")} == {entry, "mmltk-dma"}
    assert (boot / "notes.txt").read_text() == "retained"
    for record in archived:
        assert hashlib.sha256(Path(record["backup"]).read_bytes()).hexdigest() == record["sha256"]
    assert state["prune_boot"](dict(release=stable, entry=entry)) == []
    source = boot / ("vmlinuz-" + stable)
    copied = base / "copied"
    checksum = hashlib.sha256(source.read_bytes()).hexdigest()
    state["copy_verified"](source, copied, checksum)
    inode = copied.stat().st_ino
    state["copy_verified"](source, copied, checksum)
    assert copied.stat().st_ino == inode
    before = set(base.iterdir())
    original = state["shutil"].copyfileobj
    def no_space(incoming, outgoing):
        outgoing.write(b"partial")
        raise OSError(28, "controlled full filesystem")
    state["shutil"].copyfileobj = no_space
    try:
        state["copy_verified"](source, base / "failed", checksum)
    except OSError as error:
        assert error.errno == 28
    else:
        raise AssertionError("incomplete copy was accepted")
    finally:
        state["shutil"].copyfileobj = original
    assert set(base.iterdir()) == before
    def consuming_transaction(*args, **kwargs):
        assert args[0] == "dnf5" and "--setopt=keepcache=1" in args
        for name in args[args.index("install") + 1:]:
            Path(name).unlink()
    state["maintenance_command"] = consuming_transaction
    state["install_updates"]([source])
    assert hashlib.sha256(source.read_bytes()).hexdigest() == checksum
    kmods = base / "stock-kmods"
    kmods.mkdir()
    older = "7.3.6-200.fc44.x86_64"
    for release in (older, stable):
        (kmods / ("kmod-nvidia-" + release + ".rpm")).touch()
    installed = [older]
    original_run = state["run"]
    state["run"] = lambda *args, **kwargs: "\n".join(installed) if args[-1] == "kernel-core" else Path(args[-1]).stem
    request = dict(kernel=dict(release=stable))
    assert len(state["stock_kmods"](base, request)) == 2
    installed[:] = [stable]
    assert state["stock_kmods"](base, request) == [kmods / ("kmod-nvidia-" + stable + ".rpm")]
    state["run"] = original_run
    downloaded = base / "same-version.rpm"
    downloaded.write_bytes(b"another repository signature")
    state["stable_options"] = lambda: []
    locations = []
    def repository_download(*args, **kwargs):
        if args[0] == "dnf5":
            return "http://insecure/package\nhttps://first/package\nhttps://original/package\n"
        assert args[0] == "curl" and "=https" in args
        locations.append(args[-1])
        downloaded.write_bytes(source.read_bytes() if args[-1] == "https://original/package" else b"other bytes")
        return ""
    state["maintenance_command"] = repository_download
    state["recover_rpm_identity"](downloaded, checksum)
    assert downloaded.read_bytes() == source.read_bytes()
    assert locations == ["https://first/package", "https://original/package"]
    locations.clear()
    state["recover_rpm_identity"](downloaded, checksum)
    assert not locations
    try:
        state["recover_rpm_identity"](downloaded, "0" * 64)
    except RuntimeError as error:
        assert "original package bytes unavailable" in str(error)
    else:
        raise AssertionError("different package bytes were accepted")
    backup = base / "original-entry"
    backup.write_text("title Fedora\noptions root=UUID=test ro rootflags=subvol=root\n")
    expected_entry = "title Fedora (mmltk recovery)\noptions root=UUID=test ro rootflags=subvolid=123\n"
    recovery_entry = bls / "recovered.conf"
    recovery_entry.write_text("replaced during package update")
    original_image = base / "original-image"
    original_image.write_text("verified image")
    restored_image = boot / "restore-image"
    restored_image.write_text("partial")
    record = dict(entry="recovered", original=dict(options="root=UUID=test ro rootflags=subvol=root"), subvolume="123",
                  entry_sha256=hashlib.sha256(expected_entry.encode()).hexdigest(), boot_files={
                    str(recovery_entry):dict(path=str(backup), sha256=hashlib.sha256(backup.read_bytes()).hexdigest()),
                    str(restored_image):dict(path=str(original_image), sha256=hashlib.sha256(original_image.read_bytes()).hexdigest())})
    state["check_recovery"] = lambda value: None
    state["run"] = lambda *args, **kwargs: ""
    state["restore_recovery_images"](record)
    assert recovery_entry.read_text() == expected_entry and restored_image.read_bytes() == original_image.read_bytes()
    record["original"]["release"] = stable
    record["request"] = "d"*64
    request = dict(kernel=dict(release=stable), driver=dict(version="620.85.02"))
    checked = []
    def valid_stock(value):
        assert value == record["original"]
        checked.append("root")
    def valid_modules(value, driver):
        assert value == record["original"] and driver == request["driver"]["version"]
        checked.append("modules")
    def selected_stock():
        assert recovery_entry.read_bytes() == backup.read_bytes()
        return record["original"], []
    state.update(stock_package=valid_stock, stock_modules=valid_modules, latest_stock=selected_stock)
    assert state["updated_stock"](record, request) == record["original"]
    assert checked == ["root", "modules"]
    # A foreign entry and failed module verification cannot be overwritten.
    recovery_entry.write_text("foreign")
    try:
        state["updated_stock"](record, request)
    except AssertionError:
        pass
    else:
        raise AssertionError("foreign entry was accepted")
    assert recovery_entry.read_text() == "foreign" and checked == ["root", "modules"]
    state["restore_recovery_images"](record)
    def mismatched_modules(*args):
        raise RuntimeError("controlled module mismatch")
    state["stock_modules"] = mismatched_modules
    try:
        state["updated_stock"](record, request)
    except RuntimeError as error:
        assert "controlled module mismatch" in str(error)
    else:
        raise AssertionError("unverified stock modules were accepted")
    assert recovery_entry.read_text() == expected_entry
    # Resume the frozen transaction before asking for an ordinary stock entry.
    pending = dict(directory=str(base), request_sha256=record["request"])
    state["publish"](state["MAINTENANCE"] / "pending.json", json.dumps(pending))
    state["publish"](state["MAINTENANCE"] / "recovery.json", json.dumps(record))
    state["configure_boot_policy"] = lambda: None
    state["refresh_container_devices"] = lambda: None
    state["root_subvolume"] = lambda path: "1"
    read_ready = state["read_ready"]
    state["read_ready"] = lambda: None
    def frozen_request(identity, repair=False):
        assert identity == record["request"] and repair
        return base, request
    state["load_request"] = frozen_request
    assert state["prepare"]() == dict(directory=str(base), resumed=True)
    assert recovery_entry.read_text() == expected_entry
    state["read_ready"] = read_ready
    ready = state["MAINTENANCE"] / "ready.json"
    ready.write_text(json.dumps(dict(kernel=os.uname().release, package="a"*64, boot_identity="b"*64, reboot_required=True)))
    state["trial_boot"] = lambda identity: identity == "b"*64
    assert state["read_ready"]()["reboot_required"] is False
    state["trial_boot"] = lambda identity: False
    assert state["read_ready"]()["reboot_required"] is True
for already_closed in (False, True):
    state = runpy.run_path(str(Path(sys.argv[1]) / "upgrade"))["enroll_upgrade"].__globals__
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        records = base / "state"
        records.mkdir()
        prefix = base / "installed"
        source = base / "candidate"
        def deployment(directory, target, bound):
            directory.mkdir()
            (directory / "package-files.txt").write_text("sources.lock.json\n")
            (directory / "sources.lock.json").write_text(json.dumps(dict(optional_service_dropin={})))
            (directory / "gpu-unlock.lock.json").write_bytes((Path(sys.argv[1]).parent / "gpu-unlock.lock.json").read_bytes())
            lock = state["digest"](directory / "sources.lock.json")
            sources = {"sources.lock.json":lock, "builder":"a"*64, "development":"b"*64}
            if bound:
                binding = directory / "deployment.json"
                binding.write_text(json.dumps(dict(platform="fedora", devices={target:dict(device="0x2203", uuid="GPU-1")})))
                sources["deployment"] = state["digest"](binding)
            files = {path.name:state["digest"](path) for path in directory.iterdir()}
            manifest = dict(schema=1, driver=dict(abi=1, pci=[target]), sources=sources, files=files,
                            selection=hashlib.sha256(lock.encode()).hexdigest())
            (directory / "manifest.json").write_text(json.dumps(manifest))
            return state["digest"](directory / "manifest.json")
        target = "0000:02:00.0"
        previous = deployment(prefix, "0000:01:00.0", already_closed)
        candidate = deployment(source, target, True)
        pci = base / "pci" / target
        gpu = base / "gpus" / target
        pci.mkdir(parents=True)
        gpu.mkdir(parents=True)
        for name, value in {"vendor":"0x10de", "device":"0x2203", "class":"0x030000"}.items():
            (pci / name).write_text(value)
        (gpu / "information").write_text("GPU UUID: GPU-1\n")
        entry = base / "mmltk-dma.conf"
        entry.write_text("owned boot")
        state.update(BASE=records, MAINTENANCE=records / "maintenance", PREFIX=prefix, UBUNTU=False,
                     TRIAL_ENTRY=entry, IDENTITY=previous, BOOT="same-boot")
        state["trusted"] = lambda path: path.lstat()
        state["OS_RELEASE"] = dict(ID="fedora")
        verify_targets = state["verify_gpu_targets"]
        state["verify_gpu_targets"] = lambda manifest: verify_targets(manifest, pci.parent, gpu.parent)
        state["services"] = lambda path: {}
        state["run"] = lambda *args, **kwargs: {"is-active":"active", "is-enabled":"enabled"}.get(args[1], "")
        state["refresh_capture_access"] = lambda: None
        state["receipt"]("install-started", owned={str(entry):state["fingerprint"](entry)})
        state["receipt"]("trial-pending", nonce="current-trial")
        if already_closed:
            state["receipt"]("closed", nonce="earlier-trial")
        def restore_owned_package():
            state["receipt"]("closed", nonce=state["read_receipt"]("trial-pending")["nonce"])
            state["receipt"]("restore", active_module_unloaded=False)
        state["restore_system"] = restore_owned_package
        try:
            state["package"](active=False)
            raise AssertionError("retiring deployment admitted on current hardware")
        except RuntimeError as error:
            assert str(error) == ("changed NVIDIA GPU inventory" if already_closed else "missing GPU deployment identity")
        artifact = prefix / "gpu-unlock.lock.json"
        original = artifact.read_bytes()
        artifact.write_text("changed")
        try:
            state["enroll_upgrade"](source, candidate, "application")
            raise AssertionError("changed predecessor retired")
        except RuntimeError as error:
            assert "changed installed artifact" in str(error) and entry.exists()
        artifact.write_bytes(original)
        state["enroll_upgrade"](source, candidate, "application")
        history = records / "history" / previous
        assert json.loads((history / "closed.json").read_text())["nonce"] == "current-trial"
        assert json.loads((history / "restore.json").read_text())["package"] == previous
        assert {path.stem for path in records.glob("*.json")} == {"enrolling", "predecessor"}
        assert state["read_receipt"]("predecessor")["identity"] == previous
        assert (history / entry.name).read_text() == "owned boot" and not entry.exists()
        state["enroll_upgrade"](source, candidate, "application")
        assert all(json.loads(path.read_text())["package"] == candidate for path in records.glob("*.json"))
)",
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("the live DMA trial, recovery and receipts match the exact installed build", "[dma_package]") {
 const fs::path state("/host/var/lib/mmltk-dma"), installed("/host/usr/local/lib/mmltk-dma");
 if (!fs::is_regular_file("/host/run/mmltk-dma/verified.json")) SKIP("Optional installation receipt audit unavailable on this boot");
 const auto identity = scalar(state / "enrolled");
 const auto build = checkout() / "build/gpu-dma";
 REQUIRE(identity == digest(build / scalar(build / "current") / "manifest.json"));
 REQUIRE(identity == digest(installed / "manifest.json"));
 const auto manifest = read(installed / "manifest.json");
 const auto lock = read(installed / "sources.lock.json");
 const auto deployment = read(installed / "deployment.json");
 const bool ubuntu = deployment.at("platform") == "ubuntu";
 REQUIRE(manifest.at("schema") == 1);
 REQUIRE(manifest.at("sources").at("deployment") == digest(installed / "deployment.json"));
 REQUIRE(deployment.at("devices").size() == manifest.at("driver").at("pci").size());
 if (manifest.contains("stock")) {
  REQUIRE_FALSE(ubuntu);
  CHECK(manifest.at("driver").at("version") == manifest.at("stock").at("driver").at("version"));
 } else {
  auto driver = lock.at("sources").at("exporter");
  driver["pci"] = manifest.at("driver").at("pci");
  if (ubuntu) {
   const auto& pin = lock.at("ubuntu");
   driver["source"] = "Ubuntu " + pin.at("driver").at("package").get<std::string>() + " " + pin.at("driver").at("version").get<std::string>();
   CHECK(pin.at("copyright_sha256") == digest(installed / "licenses/NVIDIA"));
   CHECK(manifest.at("release") == lock.at("sources").at("linux-dmabuf").at("release"));
   for (const auto* item : {"InRelease", "main.Packages", "restricted.Packages"}) CHECK(fs::is_regular_file(installed / "provenance/ubuntu" / item));
  }
  REQUIRE(manifest.at("driver") == driver);
 }
 REQUIRE(manifest.at("driver").at("abi") == 1);
 for (const auto& [file, expected] : manifest.at("files").items()) {
  INFO(file);
  REQUIRE(expected == digest(installed / file));
 }
 for (const auto& [name, expected] : manifest.at("sources").items()) {
  if (name == "stock" || name == "deployment")
   CHECK(expected == digest(installed / (name + ".json")));
  else if (name != "development" && name != "builder")
   CHECK(expected == digest(checkout() / "platform/gpu-dma" / name));
 }
 const auto live = read("/host/run/mmltk-dma/verified.json");
 REQUIRE(live == read(state / "verify.json"));
 REQUIRE(live.at("boot") == scalar("/proc/sys/kernel/random/boot_id"));
 utsname system{};
 REQUIRE(::uname(&system) == 0);
 REQUIRE(live.at("kernel") == std::string(system.release));
 REQUIRE(live.at("driver") == manifest.at("driver").at("version"));
 REQUIRE(live.at("modules") == manifest.at("modules"));
 REQUIRE(live.at("modules").size() == 4);
 REQUIRE_FALSE(live.at("modules").contains("nvme_vram"));
 REQUIRE(live.at("file_uapi") == digest(installed / "io_uring.h"));
 REQUIRE(live.at("file_uapi") == digest(checkout() / "platform/gpu-dma/uapi/linux/io_uring.h"));
 const auto& producers = manifest.at("producers");
 REQUIRE_FALSE(live.at("modules").contains("usb_vram"));
 REQUIRE(producers.at("usb_vram").at("uapi") == digest(installed / "usb/usb_vram_uapi.h"));
 REQUIRE(producers.at("nvme_vram").at("uapi") == digest(installed / "nvme/nvme_vram_uapi.h"));
 for (const auto& [name, module] : live.at("producers").items()) {
  REQUIRE(module == producers.at(name));
  const auto path = fs::path("/sys/module") / name;
  REQUIRE(scalar(path / "version") == std::to_string(module.at("abi").get<unsigned>()));
  REQUIRE(module.at("note") == digest(path / "notes/.note.gnu.build-id"));
 }
 REQUIRE(live.at("devices").size() == manifest.at("driver").at("pci").size());
 for (const auto& pci : manifest.at("driver").at("pci")) {
  const auto bdf = pci.get<std::string>();
  const auto& expected = deployment.at("devices").at(bdf);
  REQUIRE(live.at("devices").at(bdf).at("uuid") == expected.at("uuid"));
  REQUIRE(expected.at("device") == scalar(fs::path("/sys/bus/pci/devices") / bdf / "device"));
  if (ubuntu) CHECK(live.at("devices").at(bdf).at("domain") == "none");
 }
 const auto unlock = read(installed / "gpu-unlock.lock.json").at("sources").at("gpu-unlock-ada");
 const auto bdf = unlock.at("pci").get<std::string>();
 const bool matched = deployment.at("devices").contains(bdf) && deployment.at("devices").at(bdf).at("device") == unlock.at("device");
 REQUIRE(manifest.contains("unlock") == matched);
 REQUIRE(fs::is_directory(installed / "unlock-firmware") == matched);
 REQUIRE(live.at("uapi") == digest(installed / "uapi/nv_drm_common_ioctl.h"));
 REQUIRE(live.at("donor") == digest(checkout() / "docker/nvidia-payload.json"));
 REQUIRE(live.at("selection") == manifest.at("selection"));
 REQUIRE(live.at("kernel_notes") == digest(installed / "kernel.notes"));
 REQUIRE(live.at("unlock") == manifest.contains("unlock"));
 REQUIRE(fs::exists("/sys/module/gpu_unlock") == manifest.contains("unlock"));
 REQUIRE(live.at("desktop") == true);
 REQUIRE(!live.contains("direct_root_pid"));
 CHECK(live.at("watchdog_reset_observed") == false);
 for (const auto& [name, module] : live.at("modules").items()) {
  const auto path = fs::path("/sys/module") / name;
  CHECK(live.at("driver") == scalar(path / "version"));
  std::ifstream stream(path / "notes/.note.gnu.build-id", std::ios::binary);
  std::array<std::uint8_t, 1024> bytes{};
  stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
  REQUIRE(stream.eof());
  REQUIRE(stream.gcount() > 0);
  CHECK(module.at("note") == io::sha256_hex(io::sha256_bytes({bytes.data(), static_cast<std::size_t>(stream.gcount())})));
 }
 auto get = [&](const std::string& action) {
  auto result = read(state / (action + ".json"));
  REQUIRE(result.at("action") == action);
  REQUIRE(result.at("package") == identity);
  REQUIRE(result.at("qualified") == false);
  REQUIRE(result == read(state / "receipts" / result.at("boot").get<std::string>() / (result.at("timestamp").get<std::string>() + "-" + action + ".json")));
  return result;
 };
 const auto installation = get("install");
 const auto trial = get("trial");
 const auto pending = get("trial-pending");
 const auto active = get("active");
 REQUIRE(active.at("boot") == live.at("boot"));
 REQUIRE(active.at("nonce") == live.at("trial"));
 REQUIRE(trial.at("nonce") == active.at("nonce"));
 REQUIRE(pending.at("nonce") == active.at("nonce"));
 REQUIRE(pending.at("stock") == installation.at("stock"));
 if (trial.at("boot") == live.at("boot")) CHECK_FALSE(trial.at("reboot_required").get<bool>());
 CHECK(trial.at("stock") == installation.at("stock"));
 if (fs::exists(state / "closed.json")) REQUIRE(get("closed").at("nonce") != active.at("nonce"));
 // A persistent default records the recovery entry when activated. Restoring
 // stock is a separate host operation that revokes the live trial.
 const bool persistent = fs::exists(state / "default.json");
 if (ubuntu) {
  REQUIRE_FALSE(persistent);
  CHECK(installation.at("stock").at("release") == lock.at("ubuntu").at("release"));
  CHECK(installation.at("stock").at("entry") == "0");
  CHECK(installation.at("files").contains("/boot/grub/custom.cfg"));
  CHECK(installation.at("files").contains("/boot/mmltk-dma-vmlinuz-" + manifest.at("release").get<std::string>()));
  CHECK_FALSE(installation.at("files").contains("/boot/grub/grub.cfg"));
 }
 if (persistent) {
  REQUIRE_FALSE(fs::exists(state / "default-pending.json"));
  const auto selected = get("default");
  REQUIRE(selected.at("nonce") == active.at("nonce"));
  REQUIRE(selected.at("entry") == pending.at("entry"));
  REQUIRE(selected.at("stock") == installation.at("stock"));
  const auto& recovery = selected.at("recovery");
  if (recovery.at("entry") == installation.at("stock").at("entry")) {
   REQUIRE(recovery == installation.at("stock"));
  } else {
   const auto release = recovery.at("release").get<std::string>();
   const auto entry = recovery.at("entry").get<std::string>();
   REQUIRE_FALSE(release.empty());
   REQUIRE(entry.ends_with("-" + release));
   const auto& files = recovery.at("files");
   REQUIRE(files.contains("/boot/loader/entries/" + entry + ".conf"));
   REQUIRE(files.contains("/boot/vmlinuz-" + release));
   REQUIRE(files.contains("/boot/initramfs-" + release + ".img"));
  }
 }
 if (!persistent || fs::exists(state / "restore.json")) {
  const auto restore = get("restore");
  CHECK(restore.at("stock") == installation.at("stock"));
  CHECK(restore.at("active_module_unloaded") == false);
 }
 CHECK(get("verify") == live);
}
TEST_CASE("userspace DMA repack preserves exact kernel artifacts and rejects changed kernel inputs", "[dma_package]") {
 const auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", R"(
import ast, hashlib, json, shutil, sys, tempfile
from pathlib import Path
source = Path(sys.argv[1])
text = source.read_text()
selected = [node for node in ast.parse(text).body if isinstance(node, ast.FunctionDef) and node.name in ('digest', 'require', 'reuse_kernel')]
scope = dict(Path=Path, hashlib=hashlib, json=json, shutil=shutil)
exec(compile(ast.Module(body=selected, type_ignores=[]), str(source), 'exec'), scope)
marker = '    run("depmod", "-b", stage, release)\n'
recipe = hashlib.sha256(text[:text.index(marker) + len(marker)].encode()).hexdigest()
payload = json.loads(Path('/usr/share/mmltk/nvidia-payload.json').read_text())
with tempfile.TemporaryDirectory() as temporary:
    cache = Path(temporary)
    previous = cache / ('a'*64)
    binary = cache / ('binary-' + 'b'*64)
    previous.mkdir()
    binary.mkdir()
    (cache / 'current').write_text(previous.name + '\n')
    lock = dict(sources={'nccl-vramshare': {'version': 'new'}, 'exporter': {'abi': 1}},
                distributed_sha256={'kernel.cu': 'new'}, input_sha256={})
    driver = dict(version='test', abi=1)
    inputs = {'build-package': hashlib.sha256(source.read_bytes()).hexdigest(), 'builder': 'new-builder',
              'development': 'new-payload', 'sources.lock.json': 'new-lock', 'stock': 'same-stock',
              'usb/usb_vram.c': 'same-producer', 'nccl_source.py': 'new-NCCL',
              'Dockerfile.stock-build': 'same-kernel-toolchain'}
    old = dict(inputs, **{'build-package': '110112e795ea992540cc201c3e01eb4918b84cfb8ff462375c812d34a5601d88',
                        'builder': 'original-builder', 'development': 'old-payload', 'nccl_source.py': 'old-NCCL'})
    (previous / 'sources.lock.json').write_text(json.dumps(lock))
    (previous / 'development.json').write_text(json.dumps(payload))
    (binary / 'vmlinuz').write_bytes(b'exact original kernel')
    (binary / 'nvidia.ko').write_bytes(b'exact original signed module')
    digest = scope['digest']
    record = dict(inputs=old, kernel_recipe=recipe, metadata=dict(release='retained-release', driver=driver, nccl={'old': True}),
                  files={name: digest(binary/name) for name in ('vmlinuz', 'nvidia.ko')})
    manifest = dict(binary_selection='b'*64, files={name: digest(previous/name) for name in ('sources.lock.json', 'development.json')})
    def save():
        (binary / 'binary.json').write_text(json.dumps(record))
        (previous / 'manifest.json').write_text(json.dumps(manifest))
    save()
    calls = []
    def nccl(work, stage):
        calls.append(stage)
        return dict(new=True)
    scope.update(CACHE=cache, DRIVER=driver, LOCK=lock, kernel_recipe=recipe, binary_inputs=inputs, build_nccl=nccl,
                 STOCK=None, REQUEST=None)
    def run(name):
        stage = cache/name
        stage.mkdir()
        return scope['reuse_kernel'](stage, cache, inputs)
    updated = run('positive')
    assert updated['release'] == 'retained-release' and updated['nccl'] == dict(new=True)
    assert updated['kernel_origin'] == dict(selection='b'*64, builder='original-builder')
    assert updated['boot_identity'] == digest(previous / 'manifest.json')
    for name, expected in record['files'].items():
        assert digest(cache/'positive'/name) == expected
    assert not (cache/'positive'/'binary.json').exists()
    for key in ('usb/usb_vram.c', 'stock', 'Dockerfile.stock-build'):
        before = inputs[key]
        inputs[key] = 'changed'
        assert run('refuse-' + key.replace('/', '-')) is None
        inputs[key] = before
    for property in ('platform', 'devices', 'unlock'):
        inputs['hardware'] = {property:'changed'}
        assert run('refuse-' + property) is None
    del inputs['hardware']
    del record['kernel_recipe']
    save()
    assert run('legacy-recipe-with-different-kernel') is None
    record['inputs']['build-package'] = 'unknown-recipe'
    save()
    assert run('unknown-recipe') is None
    record['kernel_recipe'] = recipe
    record['metadata']['boot_identity'] = updated['boot_identity']
    save()
    current = run('current-recipe')
    assert current['nccl'] == dict(new=True) and current['boot_identity'] == updated['boot_identity']
    record['kernel_recipe'] = 'changed-recipe'
    save()
    assert run('changed-recipe') is None
    record['kernel_recipe'] = recipe
    record['metadata']['driver'] = dict(version='different', abi=1)
    save()
    assert run('changed-driver') is None
    record['metadata']['driver'] = driver
    save()
    moved_driver = dict(driver, pci=['0000:01:00.0'])
    scope['DRIVER'] = moved_driver
    moved = run('relocated-gpu')
    assert moved['driver'] == moved_driver and moved['boot_identity'] == updated['boot_identity']
    for name, expected in record['files'].items():
        assert digest(cache/'relocated-gpu'/name) == expected
    request = dict(kernel={'version': 'stock'}, architecture='x86_64')
    prepared = dict(files={name: name + '-verified' for name in
                          ('linux.tar.gz', 'config', 'dma.patch', 'nvidia.tar.xz', 'NVIDIA-LICENSE')})
    def stock_identity(selected):
        return hashlib.sha256(json.dumps(dict(kernel=request['kernel'], driver=selected,
            architecture=request['architecture'], sources=prepared['files']), sort_keys=True).encode()).hexdigest()
    previous_driver = dict(driver, pci=['0000:01:00.0', '0000:08:00.0'])
    record['metadata']['driver'] = previous_driver
    record['inputs']['stock'] = stock_identity(previous_driver)
    inputs['stock'] = stock_identity(moved_driver)
    manifest['stock'] = request.copy()
    save()
    scope.update(STOCK=cache, REQUEST=request, prepared=prepared)
    relocated_stock = run('relocated-stock-gpu')
    assert relocated_stock['driver'] == moved_driver
    for name, expected in record['files'].items():
        assert digest(cache/'relocated-stock-gpu'/name) == expected
    prepared['files']['linux.tar.gz'] = 'changed-linux'
    assert run('refuse-changed-stock-source') is None
    scope.update(STOCK=None, REQUEST=None)
    record['metadata']['driver'] = driver
    record['inputs']['stock'] = inputs['stock'] = 'same-stock'
    save()
    scope['DRIVER'] = driver
    (binary / 'nvidia.ko').write_bytes(b'corrupted module')
    try:
        run('corrupted-module')
    except RuntimeError as error:
        assert 'artifact changed' in str(error)
    else:
        raise AssertionError('changed module reused')
    assert len(calls) == 4
print('NCCL repack preserved kernel bytes, provenance and invalidation boundaries')
)",
   (checkout() / "platform/gpu-dma/build-package").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("the donor loader resolves its recorded Torch, CUDA, NCCL and TensorRT objects", "[dma_package]") {
 const auto payload = read("/usr/share/mmltk/nvidia-payload.json");
 const auto& artifacts = payload.at("artifacts");
 const auto& selected = payload.at("nccl");
 const auto lock = read(checkout() / "platform/gpu-dma/sources.lock.json");
 CHECK(selected.at("sources") == lock.at("distributed_sha256"));
 CHECK(selected.at("patch") == digest(checkout() / "platform/gpu-dma/patches/nccl-distributed.patch"));
 CHECK(selected.at("donor").at("sha256") == lock.at("donor_sha256").at("/usr/lib/x86_64-linux-gnu/libnccl.so.2.32.6"));
 CHECK(selected.at("sha256") != selected.at("donor").at("sha256"));
 const auto probe = selected.at("probe").get<std::string>();
 REQUIRE(probe == "/opt/nvidia/libexec/mmltk-nccl-check");
 REQUIRE(artifacts.at(probe) == digest(probe));
 REQUIRE(selected.at("probe_sha256") == artifacts.at(probe));
 for (const auto* source : {"-1", "0", "1x", "2147483648"}) {
  const auto result = mmltk::testsupport::run_subprocess_capture_output({probe, source, "0", "0"});
  CHECK(result.exit_code == 2);
  CHECK(result.output_text.contains("invalid publication coordinates"));
 }
 const auto refused = mmltk::testsupport::run_subprocess_capture_output({probe, "10000", "10001", "0"});
 CHECK(refused.exit_code != 0);
 CHECK(refused.output_text.contains("publication CHECK"));
 namespace process = mmltk::frameworks::process;
 try {
  (void)process::run_captured_child_process("CUDA publication CHECK", "validator", [&](int output, int errors) {
   process::prepare_captured_output_child(output, errors);
   (void)::kill(::getpid(), SIGSTOP);
   ::execl(probe.c_str(), probe.c_str(), "0", "1", "0", nullptr);
   process::fail_child_setup(errors, process::ChildSetupStage::Exec);
  }, {}, std::chrono::milliseconds(200));
  FAIL("a stopped publication child lacked a deadline");
 } catch (const process::CapturedChildAborted& failure) { CHECK(failure.reason() == process::CapturedChildAbortReason::TimedOut); }
 for (const auto* library : {"libtorch.so", "libtorch_cpu.so", "libtorch_cuda.so", "libcudart.so.13", "libnvinfer.so.11", "libnccl.so.2"}) {
  INFO(library);
  const auto close = [](void* handle) { ::dlclose(handle); };
  std::unique_ptr<void, decltype(close)> handle(::dlopen(library, RTLD_NOW | RTLD_LOCAL), close);
  if (!handle) FAIL(::dlerror());
  link_map* mapping{};
  REQUIRE(::dlinfo(handle.get(), RTLD_DI_LINKMAP, &mapping) == 0);
  const auto file = fs::canonical(mapping->l_name);
  REQUIRE(artifacts.at(file.string()) == digest(file));
  if (std::string_view(library) == "libnccl.so.2") {
   REQUIRE(selected.at("path") == file.string());
   CHECK(selected.at("sha256") == digest(file));
   for (const auto* symbol : {"ncclMmltkPublicationCheck", "ncclMmltkPublicationObserve", "ncclMmltkWriteTail", "ncclMmltkWriteRectangle"}) CHECK(::dlsym(handle.get(), symbol) != nullptr);
  }
 }
}
}  // namespace
