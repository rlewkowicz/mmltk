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
    global BASE, LIVE, ARMING, CHECKING, IDENTITY
    BASE = Path(root)
    LIVE = BASE / "run"
    ARMING = BASE / "arming.json"
    CHECKING = BASE / "checking.json"
    IDENTITY = "test"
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
TEST_CASE("DMA exporter targets match physical GPUs before boot selection", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", R"(
import sys, tempfile
from pathlib import Path
for file in ("check", "verify"):
    exec((Path(sys.argv[1]) / file).read_text())
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    pci, driver = root / "pci", root / "nvidia"
    targets = ["0000:01:00.0", "0000:08:00.0"]
    manifest = dict(driver=dict(pci=targets))
    for index, target in enumerate(targets):
        (pci / target).mkdir(parents=True)
        (driver / target).mkdir(parents=True)
        (pci / target / "vendor").write_text("0x10de\n")
        (pci / target / "class").write_text("0x030000\n")
        (driver / target / "information").write_text("GPU UUID: GPU-" + str(index) + "\n")
    assert verify_gpu_targets(manifest, pci, driver) == dict(zip(targets, ["GPU-0", "GPU-1"]))
    def refuses(candidate):
        try:
            verify_gpu_targets(candidate, pci, driver)
        except RuntimeError:
            return
        raise AssertionError("unmatched GPU inventory was accepted")
    refuses(dict(driver=dict(pci=targets + [targets[0]])))
    refuses(dict(driver=dict(pci=["0000:09:00.0"])))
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
)",
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("DMA transactions recover only their own files, replies and boot", "[dma_package]") {
 auto result = mmltk::testsupport::run_subprocess_capture_output(
  {"python3", "-I", "-c", isolated_host_script(R"(
import sys, socket
from pathlib import Path
for file in ("check", "verify", "restore"):
    exec((Path(sys.argv[1]) / file).read_text())
def refuses(fn, reason=None):
    try:
        fn()
    except (RuntimeError, FileNotFoundError) as error:
        assert reason is None or reason in str(error), str(error)
        return
    raise AssertionError("unexpected acceptance")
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
    assert loaded() == producer
    for path, substituted in ((note,b"other"), (version,b"2"), (taint,b"OE")):
        original_bytes = path.read_bytes()
        path.write_bytes(substituted)
        assert loaded() is None
        baseline(manifest, "one", False)
        path.write_bytes(original_bytes)
    shutil.rmtree(note.parent.parent)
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
    services = lambda prefix: {unit:source}
    properties = {"FragmentPath":str(unit), "DropInPaths":""}
    def systemctl(*args):
        assert args[:3] == ("systemctl","show","-p")
        return properties[args[3]]
    run = systemctl
    operative(active=False)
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
    trial_boot = lambda: False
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
    refuses(restore_selection, "foreign one-shot file")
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
    for outcome in ("timeout","running","failed"):
        receipt("fixture", trial="trial", outcome=outcome)
        refuses(lambda: fixture_complete("trial"))
    receipt("fixture",trial="trial",outcome="passed")
    fixture_complete("trial")
    cleanup_error = True
    def command(*args, **kwargs):
        if args[0] == "journalctl":
            return "journal"
        assert args == ("grub2-editenv","-","unset","next_entry")
        if cleanup_error:
            raise RuntimeError("controlled disarm failure")
        fields.pop("next_entry")
        return ""
    run = command
    preserve_crash_evidence = lambda: None
    refuses(lambda: failed("cleanup failed"), "controlled disarm failure")
    recovery = read_receipt("recovery")
    assert recovery["desktop_recovery_required"] and "controlled disarm failure" in recovery["reason"]
    assert ARMING.exists() and fields["next_entry"] == TRIAL and not (BASE/"closed.json").exists()
    assert list((BASE/"receipts"/BOOT).glob("*-kernel-0.txt"))
    cleanup_error = False
    failed("retry")
    assert read_receipt("closed")["nonce"] == "failed-arm" and not ARMING.exists()
    assert "next_entry" not in fields and stock() == state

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
    trial_boot = lambda: True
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
    staged.update(selection="selected",driver="driver",devices={"pci":dict(uuid="gpu",bar_start=1,bar_bytes=2,domain="none")},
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
    refuses(current_trial,"stale trial")
    trial_boot = lambda: False
    health = lambda: 42
    check_boot = running_stock
    running_stock = lambda observed, *unused: check_boot(observed, release, args)
    recover()
    returned = read_receipt("returned")
    assert returned["direct_root_pid"] == 42 and returned["stock"] == state
    assert read_receipt("closed")["nonce"] == "trial" and not live.exists()
    assert list((BASE/"receipts"/BOOT).glob("*-kernel--1.txt"))
    preflight = lambda armed: state
    verify_files = lambda: None
    checked = inspection(True)
    assert checked["restored"] and not checked["reboot_required"]
    trial_boot = lambda: True
    assert restore()["reboot_required"] and inspection(True)["reboot_required"]
)"),
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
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
    TRIAL_ENTRY.write_text("candidate")
    receipt("install-started",stock=newer,paths=[str(TRIAL_ENTRY)],owned={str(TRIAL_ENTRY):fingerprint(TRIAL_ENTRY)})
    verify_files = lambda: {}
    trial_boot = lambda: False
    def command(*args, **kwargs):
        assert args[0] == "grub2-set-default"
        fields["saved_entry"] = args[1]
        return ""
    run = command
    activate_default(older)
    nonce = read_receipt("default")["nonce"]
    assert fields["saved_entry"] == TRIAL and not (BASE / "default-pending.json").exists()
    assert not (LIVE / "verified.json").exists()
    trial_boot = lambda: True
    BOOT = "first-custom-boot"
    assert current_trial()["nonce"] == nonce and read_receipt("active")["boot"] == BOOT
    publish(LIVE / "verified.json", "{}")
    BOOT = "second-custom-boot"
    assert current_trial()["nonce"] == nonce and read_receipt("active")["boot"] == BOOT
    assert not (LIVE / "verified.json").exists()
    verify_boot = lambda manifest: None
    recover()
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
    state.update(BASE=base / "state", MAINTENANCE=base / "state/maintenance", BOOT_ROOT=boot,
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
    ready = state["MAINTENANCE"] / "ready.json"
    ready.write_text(json.dumps(dict(kernel=os.uname().release, reboot_required=True)))
    assert state["read_ready"]()["reboot_required"] is False
)",
   (checkout() / "platform/gpu-dma/host").string()});
 INFO(result.output_text);
 REQUIRE(result.exit_code == 0);
}
TEST_CASE("the live DMA trial, recovery and receipts match the exact installed build", "[dma_package]") {
 const fs::path state("/host/var/lib/mmltk-dma"), installed("/host/usr/local/lib/mmltk-dma");
 const auto identity = scalar(state / "enrolled");
 const auto build = checkout() / "build/gpu-dma";
 REQUIRE(identity == digest(build / scalar(build / "current") / "manifest.json"));
 REQUIRE(identity == digest(installed / "manifest.json"));
 const auto manifest = read(installed / "manifest.json");
 const auto lock = read(installed / "sources.lock.json");
 REQUIRE(manifest.at("schema") == 1);
 if (manifest.contains("stock")) {
  CHECK(manifest.at("driver").at("version") == manifest.at("stock").at("driver").at("version"));
  CHECK(manifest.at("driver").at("pci") == lock.at("sources").at("exporter").at("pci"));
 } else {
  REQUIRE(manifest.at("driver") == lock.at("sources").at("exporter"));
 }
 REQUIRE(manifest.at("driver").at("abi") == 1);
 for (const auto& [file, expected] : manifest.at("files").items()) {
  INFO(file);
  REQUIRE(expected == digest(installed / file));
 }
 for (const auto& [name, expected] : manifest.at("sources").items()) {
  if (name == "stock")
   CHECK(expected == digest(installed / "stock.json"));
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
 REQUIRE(live.at("devices").size() == 2);
 REQUIRE(live.at("uapi") == digest(installed / "uapi/nv_drm_common_ioctl.h"));
 REQUIRE(live.at("donor") == digest(checkout() / "docker/nvidia-payload.json"));
 REQUIRE(live.at("selection") == manifest.at("selection"));
 REQUIRE(live.at("kernel_notes") == digest(installed / "kernel.notes"));
 REQUIRE(live.at("unlock") == false);
 REQUIRE_FALSE(fs::exists("/sys/module/gpu_unlock"));
 REQUIRE(live.at("trial") == read(state / "active.json").at("nonce"));
 REQUIRE(live.at("desktop") == true);
 REQUIRE(live.at("direct_root_pid").get<int>() > 1);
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
 auto installation = get("install");
 auto trial = get("trial");
 auto restore = get("restore");
 CHECK(trial.at("boot") != live.at("boot"));
 CHECK(restore.at("stock") == installation.at("stock"));
 CHECK(trial.at("stock") == installation.at("stock"));
 CHECK(restore.at("active_module_unloaded") == false);
 CHECK(get("verify") == live);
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
