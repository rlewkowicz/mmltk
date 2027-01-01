#include "gpu_dma_host.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include <algorithm>
#include <sstream>
#include "common/io/file_digest.h"
#include "frameworks/process/subprocess_utils.h"
#include <csignal>
#include <chrono>
#include <unistd.h>
#include "test_support/process/subprocess_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <array>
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
using namespace dma_fixture;
using namespace py::literals;
using mmltk::testsupport::read_text_file;
using py::cpp_function;
using py::dict;
using py::list;
using py::object;
using py::str;
using py::tuple;

std::string changed(std::string source, std::string_view before, std::string_view after) {
  for (auto at = source.find(before); at != std::string::npos;
       at = source.find(before, at + after.size()))
    source.replace(at, before.size(), after);
  return source;
}

std::string token(char digit) {
  return std::string(64, digit);
}

std::string uuid(const dict& g) {
  return text(g["uuid"].attr("uuid4")());
}

std::string digest(const fs::path& file) {
  return io::sha256_hex(io::sha256_file(file));
}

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
  for (std::string file; std::getline(input, file);)
    CHECK(inventory.insert(file).second);
  for (const auto& entry : fs::recursive_directory_iterator(directory)) {
    REQUIRE_FALSE(entry.is_symlink());
    if (entry.is_regular_file())
      CHECK(inventory.erase(entry.path().lexically_relative(directory).string()) == 1);
  }
  CHECK(inventory.empty());
  const auto layout = read(directory / "storage-layout.json");
  CHECK(layout.at("schema") == 2);
  CHECK(layout.at("devices").empty());
  CHECK(layout.at("default_shards") == 0);
  CHECK(layout.at("test_budget_bytes") == 0);
  CHECK(layout.at("compile_contract").at("raw_target_admitted") == false);
  CHECK(lock.at("sources").at("linux-dmabuf").at("empty_patch") ==
        fs::is_empty(directory / "patches/linux-file-dmabuf.patch"));
  const auto& camera = lock.at("producers").at("usb_vram");
  REQUIRE(camera.at("abi") == 2);
  for (const auto* source : {"usb/usb_vram.c", "usb/usb_vram_uapi.h"})
    CHECK(lock.at("input_sha256").at(std::string("platform/gpu-dma/") + source) ==
          digest(directory / source));
  CHECK(camera.at("source") == "usb");
  CHECK(camera.at("uapi") == "usb/usb_vram_uapi.h");
  const auto& producer = lock.at("producers").at("nvme_vram");
  REQUIRE(producer.at("abi") == 3);
  CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram.c") ==
        digest(directory / "nvme/nvme_vram.c"));
  CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram_records.h") ==
        digest(directory / "nvme/nvme_vram_records.h"));
  CHECK(lock.at("input_sha256").at("platform/gpu-dma/nvme/nvme_vram_uapi.h") ==
        digest(directory / producer.at("uapi").get<std::string>()));
  const auto payload = read("/usr/share/mmltk/nvidia-payload.json");
  CHECK(payload.at("manifest") == read(checkout() / "docker/nvidia-payload.json"));
  CHECK(payload.at("selection_sha256") == lock.at("input_sha256").at("docker/nvidia-payload.json"));
}

TEST_CASE("Raw admission requires a complete protected namespace and partition inventory",
          "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check", "host/admit-raw-target"});
    const auto candidate = uuid(g);
    list devices;
    dict profile("schema"_a = 2, "default_shards"_a = 0, "devices"_a = devices);
    auto verify = [&] {
      g["check_protected"](profile, "selected", candidate);
    };
    refuses(verify, "incomplete protected storage profile");
    for (int n = 0; n != 4; ++n) {
      const auto serial = "storage" + std::to_string(n);
      dict disk("serial"_a = serial);
      devices.append(disk);
      refuses(verify, "incomplete protected storage profile");
      profile["default_shards"] = n + 1;
      refuses(verify, "incomplete protected namespace");
      const auto partitions = items(uuid(g), uuid(g));
      disk["protected_partuuids"] = partitions;
      verify();
      refuses([&] { g["check_protected"](profile, serial, candidate); }, "protected namespace");
      for (auto partition : partitions)
        refuses([&] { g["check_protected"](profile, "selected", partition); },
                "protected namespace");
    }
    devices[3]["protected_partuuids"] = items("invalid");
    refuses(verify, "incomplete protected namespace");
  });
}

TEST_CASE("an unfinished one-shot request disarms only the package trial", "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check"});
    const object select = g["recovery_selection"];
    const auto armed = select(dict("saved_entry"_a = "desktop", "next_entry"_a = "trial"), "trial");
    const auto stock = select(dict("saved_entry"_a = "desktop"), "trial");
    REQUIRE(Json::parse(dumps(items(armed, stock))) ==
            Json::parse(R"([["desktop",true],["desktop",false]])"));
    for (const auto& bad : {dict(), dict("saved_entry"_a = "desktop", "next_entry"_a = "other"),
                            dict("saved_entry"_a = "trial")})
      refuses([&] { select(bad, "trial"); }, {}, PyExc_RuntimeError);
  });
}

std::string ubuntu_driver_version(const dict& pin) {
  const auto version = text(pin["driver"]["version"]);
  return version.substr(0, version.find('-'));
}

TEST_CASE("Ubuntu DMA source selection requires authenticated indexes and pinned DEBs",
          "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check", "prepare-ubuntu"});
    const dict pin = load_json(package() / "sources.lock.json")["ubuntu"];
    const auto version = ubuntu_driver_version(pin);
    const auto cache = base / "ubuntu", release = cache / "InRelease",
               index = cache / "main.Packages";
    const dict modules = pin["modules"];
    const auto module = text(modules["package"]), deb = text(modules["version"]),
               sha = text(modules["sha256"]);
    const auto name = module + "_" + deb + "_amd64.deb";
    REQUIRE(module == "linux-modules-" + text(pin["release"]));
    const auto paragraph = "Package: " + module + "\nVersion: " + deb +
                           "\nArchitecture: amd64\nSHA256: " + sha +
                           "\nFilename: pool/main/l/linux/" + name;
    const object select = g["package_path"];
    REQUIRE(select(paragraph, modules).cast<fs::path>().filename() == name);
    for (const auto& bad :
         {changed(paragraph, "amd64", "arm64"), changed(paragraph, sha, token('0')),
          changed(paragraph, "pool/main", "pool/universe"), paragraph + "\n\n" + paragraph})
      refuses([&] { select(bad, modules); });
    put(index, paragraph);
    const auto suite = text(pin["suite"]);
    put(release, "Origin: Ubuntu\nSuite: " + suite + "\nVersion: " + text(pin["version"]) +
                     "\nSHA256:\n " + digest(index) + " " + std::to_string(fs::file_size(index)) +
                     " main/binary-amd64/Packages\n");
    put(cache / name, "substituted archive");
    auto authenticate = [&](bool trusted) {
      g["run"] = cpp_function([trusted](const std::string& command, const std::string& option,
                                        const std::string& keyring, const std::string& output,
                                        const fs::path& to, const fs::path& from) {
        REQUIRE(command == "gpgv");
        REQUIRE(option == "--keyring");
        REQUIRE(keyring == "/usr/share/keyrings/ubuntu-archive-keyring.gpg");
        REQUIRE(output == "--output");
        if (!trusted)
          throw std::runtime_error("untrusted release");
        fs::copy_file(from, to);
      });
    };
    auto attempt = [&](const std::string& expected, std::string_view reason) {
      const auto work = base / "work";
      fs::create_directory(work);
      refuses([&] { g["prepare"](cache, work, work / "stage", pin, expected); }, reason);
      fs::remove_all(work);
    };
    authenticate(false);
    attempt(version, "untrusted release");
    authenticate(true);
    attempt("foreign", "inconsistent Ubuntu source pins");
    attempt(version, "changed Ubuntu package");
    put(index, paragraph + "\n\n");
    attempt(version, "changed Ubuntu archive index");
    put(release, changed(read_text_file(release), suite, "foreign"));
    attempt(version, "signed Ubuntu release differs");
  });
}

bool same(py::handle left, py::handle right) {
  return left.equal(right);
}

// A callback retaining an original function can form a cycle back to its
// globals that Python cannot see through the native capture.
struct CallbackScope {
  dict& globals;

  ~CallbackScope() { globals.clear(); }
};

cpp_function ignore() {
  return cpp_function([](py::args, py::kwargs) {});
}

cpp_function trust_fixture() {
  return cpp_function([](py::object path) { return path.attr("lstat")(); });
}

fs::path stage_install(dict& g, const dict& manifest) {
  const auto prefix = g["PREFIX"].cast<fs::path>();
  const auto policy = prefix / "host/mmltk-redroid.conf";
  fs::create_directories(policy.parent_path());
  fs::copy_file(package() / "host" / policy.filename(), policy);
  for (const auto* name : {"vmlinuz", "config", "System.map"})
    put(prefix / name, name);
  fs::create_directories(prefix / "lib/modules" / text(manifest["release"]));
  g["trusted"] = trust_fixture();
  g["package"] = cpp_function([manifest] { return manifest; });
  g["build_initramfs"] =
      cpp_function([](const fs::path& path, py::args) { put(path, "initramfs"); });
  return policy;
}

void check_files(const dict& files, const fs::path& root = {}) {
  for (auto [file, sha] : files)
    REQUIRE(digest(root / text(file)) == text(sha));
}

std::string option_line(const std::string& entry, const std::string& prefix) {
  std::istringstream lines(entry);
  for (std::string line; std::getline(lines, line);) {
    const auto start = line.find_first_not_of(" \t");
    if (start != std::string::npos && line.compare(start, prefix.size(), prefix) == 0)
      return line.substr(start + prefix.size());
  }
  throw std::runtime_error("missing boot entry line " + prefix);
}

constexpr auto ubuntu_grub = R"grub(if [ -s $prefix/grubenv ]; then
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
)grub";

TEST_CASE("Ubuntu GRUB preserves stock recovery through persistent DMA activation",
          "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check", "host/verify", "host/install", "host/restore"});
    const auto prefix = base / "package", boot = base / "boot", entry = boot / "grub/custom.cfg";
    const auto arming = base / "arming.json", live = base / "run/verified.json";
    g["UBUNTU"] = true;
    g["TRIAL_ENTRY"] = entry;
    auto lock = load_json(package() / "sources.lock.json");
    dict pin = lock["ubuntu"];
    g["OS_RELEASE"] = dict("ID"_a = "ubuntu", "VERSION_ID"_a = pin["version"]);
    const auto release = text(pin["release"]), driver = ubuntu_driver_version(pin);
    const auto custom = text(lock["sources"]["linux-dmabuf"]["release"]) + "-nv" + driver;
    dict manifest("release"_a = custom, "boot_identity"_a = token('b'), "modules"_a = dict(),
                  "driver"_a = dict("pci"_a = items("0000:43:00.0"), "version"_a = driver));
    const std::string root = "11111111-1234-5678-9012-333333333333";
    const auto grub = put(entry.parent_path() / "grub.cfg",
                          changed(changed(ubuntu_grub, "ROOT", root), "KERNEL", release));
    const auto env = put(entry.parent_path() / "grubenv", std::string(1024, '#'));
    put(base / "etc/default/grub", "GRUB_DEFAULT=0\n");
    put(base / "etc/grub.d/41_custom", "custom.cfg");
    const auto kernel = put(boot / ("vmlinuz-" + release), "stock kernel");
    const auto image = put(boot / ("initrd.img-" + release), "stock initramfs");
    const auto config = put(boot / ("config-" + release), "stock config");
    pin["config_sha256"] = digest(config);
    put(prefix / "sources.lock.json", dumps(lock));
    put(base / "usr/lib/modules" / release / "modules.dep", "stock");
    const auto loaded = put(base / "sys/module/nvidia/version", driver);
    const auto libraries = base / "usr/lib/x86_64-linux-gnu";
    for (const std::string library : {"libnvidia-ml", "libcuda"})
      fs::create_symlink(put(libraries / (library + ".so." + driver), "library"),
                         libraries / (library + ".so.1"));
    const auto policy = stage_install(g, manifest);
    fs::create_directory(prefix / "systemd");
    REQUIRE(g["services"](prefix)[py::cast(base / "etc/modules-load.d/mmltk-redroid.conf")]
                .cast<fs::path>() == policy);
    fs::create_directories(base / "var/log/journal");
    fs::create_directories(base / "sys/class/iommu");
    const auto running = py::module_::import("types").attr("SimpleNamespace")(
        "machine"_a = "x86_64", "release"_a = release);
    const ScopedAttribute uname(g["os"], "uname", cpp_function([running] { return running; }));
    const ScopedAttribute which(g["shutil"], "which",
                                cpp_function([](py::args, py::kwargs) { return true; }));
    dict system("UUID"_a = root, "SOURCE"_a = "/dev/nvme1n1p2", "FSTYPE"_a = "ext4",
                "TARGET"_a = "/");
    dict versions("stock"_a = driver, "package"_a = pin["modules"]["version"]);
    const auto trial = text(g["TRIAL"]);
    dict fields;
    list requested;
    g["run"] = cpp_function([release, pin, kernel, config, env, trial, system, fields, versions,
                             requested](py::args args, py::kwargs) mutable -> std::string {
      const auto command = text(args[0]);
      if (command == "modinfo") {
        REQUIRE(args.equal(py::make_tuple("modinfo", "-k", release, "-F", "version", "nvidia")));
        return text(versions["stock"]);
      }
      if (command == "modprobe")
        requested.append(args[1]);
      else if (command == "findmnt")
        return text(system[args[3]]);
      else if (command == "dpkg-query") {
        if (text(args[1]) != "-S")
          return "install ok installed\tamd64\t" + text(versions["package"]);
        const auto file = text(args[2]);
        REQUIRE((file == kernel || file == config));
        return (file == kernel ? "linux-image-" + release : text(pin["modules"]["package"])) +
               ": " + file;
      } else if (command == "grub-editenv") {
        REQUIRE(text(args[1]) == env);
        if (args.equal(py::make_tuple(command, env.string(), "list"))) {
          std::string result;
          for (auto [key, value] : fields)
            result += text(key) + "=" + text(value) + "\n";
          return result;
        }
        if (args.equal(py::make_tuple(command, env.string(), "set", "saved_entry=" + trial)))
          fields["saved_entry"] = trial;
        else {
          REQUIRE(args.size() == 4);
          REQUIRE(text(args[2]) == "unset");
          REQUIRE((text(args[3]) == "saved_entry" || text(args[3]) == "next_entry"));
          fields.attr("pop")(args[3], py::none());
        }
      } else if (command == "systemctl")
        return "active";
      else if (command == "journalctl")
        return "Linux version fixture";
      else
        REQUIRE((command == "grub-probe" || command == "grub-script-check"));
      return {};
    });
    const dict state = g["stock"]();
    const auto options = text(state["options"]);
    REQUIRE(text(state["entry"]) == "0");
    REQUIRE(options.starts_with("root=UUID=" + root + " ro quiet"));
    REQUIRE(g["root_modules"]().equal(py::make_tuple("nvme", "nvme_core", "ext4")));
    const auto cmdline =
        put(base / "proc/cmdline", "BOOT_IMAGE=/boot/vmlinuz-" + release + " " + options);
    const auto stock_args = read_text_file(cmdline);
    const object preflight = g["preflight"];
    REQUIRE(preflight().equal(state));
    versions["stock"] = "foreign";
    refuses(preflight, "stock Ubuntu NVIDIA");
    versions["stock"] = driver;
    const auto link = libraries / "libcuda.so.1", target = fs::read_symlink(link);
    fs::remove(link);
    fs::create_symlink(put(libraries / "libcuda.so.foreign", "old library"), link);
    refuses(preflight, "libcuda differs");
    fs::remove(link);
    fs::create_symlink(target, link);
    put(loaded, "prior");
    running.attr("release") = "previous-dma";
    const auto note = put(loaded.parent_path() / "notes/.note.gnu.build-id", "previous module");
    const auto notes = put(base / "sys/kernel/notes", "previous kernel");
    const dict previous("release"_a = running.attr("release"),
                        "driver"_a = dict("version"_a = "prior"), "boot_identity"_a = token('d'),
                        "files"_a = field("kernel.notes", digest(notes)),
                        "modules"_a = dict("nvidia"_a = dict("note"_a = digest(note))));
    refuses([&] { g["ubuntu_driver"](driver, release, previous); }, "predecessor");
    const auto previous_args = "mmltk_dma=" + text(previous["boot_identity"]);
    put(cmdline, previous_args);
    g["ubuntu_driver"](driver, release, previous);
    const auto payload = dumps(previous), identity = io::sha256_text_hex(payload);
    const auto archived = put(base / ("mmltk-dma-" + identity) / "manifest.json", payload);
    g["receipt"]("predecessor", "identity"_a = identity);
    REQUIRE(preflight().equal(state));
    put(note, "foreign");
    refuses(preflight, "predecessor");
    put(archived, "foreign");
    refuses(preflight, "manifest changed");
    fs::remove(base / "predecessor.json");
    running.attr("release") = release;
    put(loaded, driver);
    put(cmdline, stock_args);
    for (auto [key, value] : dict("FSTYPE"_a = "btrfs", "SOURCE"_a = "/dev/dm-0",
                             "TARGET"_a = "/boot", "UUID"_a = std::string(36, '0'))) {
      const object before = system[key];
      system[key] = value;
      refuses(preflight);
      system[key] = before;
    }
    versions["package"] = "foreign";
    refuses(preflight, "package changed");
    versions["package"] = pin["modules"]["version"];
    const auto menu = read_text_file(grub);
    auto customized = changed(menu, "set default=\"0\"", "set default=\"mmltk-dma-local\"");
    customized = changed(customized, "source $prefix/custom.cfg", "source /foreign");
    REQUIRE(text(g["ubuntu_menu"](customized, release, root)) == options);
    for (const auto& bad : {changed(menu, "quiet", "quiet mitigations=off"),
                            changed(menu, "linux /boot/", "linux /other/"),
                            changed(menu, "root=UUID=" + root, "root=UUID=foreign")})
      refuses([&] { g["ubuntu_menu"](bad, release, root); });
    for (const auto* key : {"next_entry", "prev_saved_entry", "env_block"}) {
      fields[key] = "foreign";
      refuses(preflight);
      fields.clear();
    }
    fields["saved_entry"] = "mmltk-dma-local";
    REQUIRE(preflight().equal(state));
    fields.clear();
    put(entry, "foreign");
    refuses(preflight, "foreign Ubuntu");
    fs::remove(entry);
    g["receipt"]("enrolling", "application"_a = "application");
    const auto public_config = put(boot / ("config-" + custom), "foreign");
    const object install = g["install"];
    refuses(install, "foreign destination");
    REQUIRE(read_text_file(public_config) == "foreign");
    fs::remove(public_config);
    const dict installed = install();
    REQUIRE(requested.equal(str(read_text_file(policy)).attr("splitlines")()));
    REQUIRE(text(installed["files"][str(public_config.string())]) == digest(public_config));
    REQUIRE(digest(public_config) == digest(prefix / "config"));
    put(cmdline, previous_args);
    REQUIRE(g["inspection"](false)["reboot_required"].cast<bool>());
    put(cmdline, stock_args);
    REQUIRE(same(install()["stock"], state));
    REQUIRE(fields.empty());
    put(public_config, "changed");
    refuses(install, "foreign destination");
    put(public_config, read_text_file(prefix / "config"));
    check_files(state["files"]);
    const auto contents = read_text_file(entry);
    REQUIRE(contents.contains("--id mmltk-dma"));
    REQUIRE(contents.contains("nvidia-drm.peer_vidmem_target=0000:43:00.0"));
    REQUIRE(str(contents).attr("count")("mitigations=off").cast<int>() == 1);
    REQUIRE_FALSE(contents.contains("gpu_unlock"));
    REQUIRE(contents.contains(R"(if [ "${saved_entry}" = "mmltk-dma" ])"));
    for (auto path : g["boot_files"](custom))
      REQUIRE(text(path.attr("name")).starts_with("mmltk-dma-"));
    const object restore = g["restore"];
    REQUIRE(same(restore()["stock"], state));
    g["verify_files"] = g["package"];
    g["arm"]("interrupted");
    const dict saved("saved_entry"_a = trial);
    REQUIRE(fields.equal(saved));
    REQUIRE(fs::exists(arming));
    fields["next_entry"] = "foreign";
    refuses(restore, "foreign Ubuntu");
    fields["next_entry"] = trial;
    put(entry, "changed");
    refuses(restore, "owned boot entry");
    REQUIRE(text(fields["next_entry"]) == trial);
    put(entry, contents);
    g["preserve_crash_evidence"] = ignore();
    g["recover"]();
    REQUIRE(fields.equal(dict("saved_entry"_a = trial, "next_entry"_a = trial)));
    REQUIRE_FALSE(fs::exists(arming));
    REQUIRE(text(g["read_receipt"]("recovery")["nonce"]) == "interrupted");
    REQUIRE(same(restore()["stock"], state));
    REQUIRE(fields.empty());
    put(image, "changed");
    refuses([&] { g["arm"]("unsafe"); }, "artifacts changed");
    put(image, "stock initramfs");
    REQUIRE(fields.empty());
    auto arm = [&] {
      const dict armed = g["arm"]("next");
      g["receipt"]("trial", "nonce"_a = "next", **armed);
      REQUIRE(fs::remove(arming));
      REQUIRE(fields.equal(saved));
      return armed;
    };
    arm();
    g["BOOT"] = "new-boot";
    running.attr("release") = custom;
    manifest["files"] = field("kernel.notes", digest(put(notes, "kernel notes")));
    put(base / "proc/sys/kernel/tainted", "0");
    const auto actual = "BOOT_IMAGE=" + option_line(contents, "linux ");
    put(cmdline, actual);
    REQUIRE(same(g["verify_boot"](manifest), manifest["files"]["kernel.notes"]));
    REQUIRE_FALSE(arm()["reboot_required"].cast<bool>());
    g["receipt"]("active", "nonce"_a = "next");
    const dict verified = g["receipt"]("verify", "trial"_a = "next");
    g["publish"](live, dumps(verified));
    const dict status = g["inspection"](true);
    REQUIRE(status["verified"].cast<bool>());
    REQUIRE_FALSE(status["reboot_required"].cast<bool>());
    for (const auto& unexpected : {std::string("foreign"), trial}) {
      fields["next_entry"] = unexpected;
      refuses([&] { g["inspection"](true); },
              unexpected == "foreign" ? "foreign Ubuntu" : "unexpected next-boot");
      REQUIRE(fields.equal(dict("saved_entry"_a = trial, "next_entry"_a = unexpected)));
      REQUIRE(load_json(live).equal(verified));
    }
    fields.attr("pop")("next_entry");
    for (const auto& bad : {actual + " mitigations=off", changed(actual, "43:00", "01:00"),
                            actual + " init=/bin/sh"}) {
      put(cmdline, bad);
      refuses([&] { g["verify_boot"](manifest); });
    }
    put(cmdline, actual);
    put(base / "sys/class/iommu/ivhd0", "active");
    refuses([&] { g["verify_boot"](manifest); }, "IOMMU");
  });
}

cpp_function trial_boot(bool active) {
  return cpp_function([active](py::args) { return active; });
}

void gpu_files(const fs::path& pci, const fs::path& information, const std::string& device,
               const std::string& id) {
  put(pci / "vendor", "0x10de\n");
  put(pci / "device", device + "\n");
  put(pci / "class", "0x030000\n");
  put(information, "GPU UUID: " + id + "\n");
}

constexpr auto first = "0000:01:00.0", second = "0000:08:00.0";

struct GpuInventory {
  fs::path pci, driver, prefix, binding, information;
  dict g, devices, deployment, manifest;

  explicit GpuInventory(const fs::path& base)
      : pci(base / "sys/bus/pci/devices"),
        driver(base / "proc/driver/nvidia/gpus"),
        prefix(base / "package"),
        binding(prefix / "deployment.json"),
        information(driver / second / "information"),
        g(host(base, {"host/check", "host/verify"})),
        deployment("platform"_a = "fedora", "devices"_a = devices) {
    g["OS_RELEASE"] = dict("ID"_a = "fedora");
    int index = 0;
    for (const auto* target : {first, second}) {
      const auto id = "GPU-" + std::to_string(index++);
      devices[target] = dict("uuid"_a = id, "device"_a = "0x2783");
      gpu_files(pci / target, driver / target / "information", "0x2783", id);
    }
    const auto sha = digest(put(binding, dumps(deployment)));
    fs::copy_file(package() / "gpu-unlock.lock.json", prefix / "gpu-unlock.lock.json");
    manifest =
        dict("driver"_a = dict("pci"_a = items(first, second)),
             "files"_a = field("deployment.json", sha), "sources"_a = dict("deployment"_a = sha));
  }
};

void producer_files(const fs::path& directory, const std::string& note,
                    const std::string& version) {
  put(directory / "notes/.note.gnu.build-id", note);
  put(directory / "version", version);
  put(directory / "taint", "O");
}

TEST_CASE("DMA exporter targets match physical GPUs before boot selection", "[dma_package]") {
  isolated([](const fs::path& base) {
    GpuInventory gpu(base);
    auto& g = gpu.g;
    auto& manifest = gpu.manifest;
    auto verify = [&](const dict& candidate) {
      return g["verify_gpu_targets"](candidate, gpu.pci, gpu.driver);
    };
    dict expected;
    expected[first] = "GPU-0";
    expected[second] = "GPU-1";
    REQUIRE(verify(manifest).equal(expected));
    auto reject = [&](const dict& candidate) {
      refuses([&] { verify(candidate); }, {}, PyExc_RuntimeError);
    };
    for (const auto& targets : {items(first, second, first), items("0000:09:00.0")}) {
      auto candidate = manifest.attr("copy")();
      candidate["driver"] = dict("pci"_a = targets);
      reject(candidate);
    }
    dict candidate = manifest.attr("copy")();
    candidate["unlock"] = dict("pci"_a = first, "device"_a = "0x2203");
    reject(candidate);
    put(gpu.pci / first / "device", "0x2203\n");
    reject(manifest);
    gpu.devices[first]["device"] = "0x2203";
    put(gpu.binding, dumps(gpu.deployment));
    reject(manifest);
    const auto sha = digest(gpu.binding);
    manifest["files"]["deployment.json"] = sha;
    manifest["sources"]["deployment"] = sha;
    reject(manifest);
    manifest["unlock"] = load_json(gpu.prefix / "gpu-unlock.lock.json");
    REQUIRE(text(verify(manifest)[first]) == "GPU-0");
    put(gpu.pci / second / "vendor", "0x144d\n");
    put(gpu.pci / second / "class", "0x010802\n");
    reject(manifest);
    put(gpu.pci / second / "vendor", "0x10de\n");
    put(gpu.pci / second / "class", "0x030200\n");
    put(gpu.information, "GPU UUID: GPU-0\n");
    reject(manifest);
    fs::remove(gpu.information);
    reject(manifest);
    const auto notes = digest(put(base / "sys/kernel/notes", "notes"));
    const auto cmdline = put(base / "proc/cmdline", "mitigations=off");
    put(base / "proc/sys/kernel/tainted", "4096");
    manifest = dict("release"_a = g["os"].attr("uname")().attr("release"), "modules"_a = dict(),
                    "driver"_a = dict("pci"_a = items(first, second)),
                    "boot_identity"_a = token('a'), "files"_a = field("kernel.notes", notes));
    g["IDENTITY"] = token('b');
    g["trial_boot"] = trial_boot(true);
    g["selection"] = cpp_function([] { return dict(); });
    list commands;
    dict journal("message"_a = "Linux version fixture");
    auto command = [&](bool unlock) {
      g["run"] = cpp_function(
          [commands, journal, unlock](py::args args, py::kwargs) mutable -> std::string {
            commands.append(args);
            if (text(args[0]) == "systemctl")
              return "active";
            if (unlock && args.contains("--lines=1"))
              return "Linux version fixture";
            return text(journal["message"]);
          });
    };
    command(false);
    auto check_boot = [&] {
      return text(g["verify_boot"](manifest));
    };
    REQUIRE(check_boot() == notes);
    for (const auto* message : {"NVRM: Xid (PCI:0000:01:00): 79, GPU has fallen off the bus.",
                                "NVRM: Xid (PCI:0000:08:00): 154, GPU recovery action changed from "
                                "0x0 (None) to 0x1 (PF FLR)"}) {
      journal["message"] = message;
      refuses(check_boot, message, PyExc_RuntimeError);
    }
    std::string pattern;
    for (auto command_args : commands) {
      const auto args = py::reinterpret_borrow<tuple>(command_args);
      if (text(args[0]) != "journalctl")
        continue;
      REQUIRE(args.contains("--boot=" + changed(text(g["BOOT"]), "-", "")));
      REQUIRE(args.contains("--dmesg"));
      REQUIRE(args.contains("--lines=1"));
      for (auto arg : args)
        if (text(arg).starts_with("--grep="))
          pattern = text(arg).substr(7);
      break;
    }
    REQUIRE_FALSE(pattern.empty());
    for (const auto* line : {"NVRM: Xid (PCI:0000:09:00): 79, unrelated GPU",
                             "NVRM: Xid (PCI:0000:01:00): 45, channel cleanup"})
      REQUIRE(g["re"].attr("search")(pattern, line).is_none());
    const auto directory = base / "sys/module/gpu_unlock";
    producer_files(directory, "unlock-note", "2.0.0");
    put(directory / "parameters/targets", first);
    manifest["unlock"] = dict("pci"_a = first, "version"_a = "2.0.0",
                              "note"_a = digest(directory / "notes/.note.gnu.build-id"));
    put(cmdline, std::string("mitigations=off gpu_unlock.targets=") + first);
    command(true);
    const auto marker = std::string("pci ") + first + ": gpu_unlock: ";
    journal["message"] = marker + "unlocked";
    REQUIRE(check_boot() == notes);
    for (const auto& message :
         {marker + "unlock failed (-5)", std::string("pci 0000:09:00.0: gpu_unlock: unlocked")}) {
      journal["message"] = message;
      refuses(check_boot, "did not complete", PyExc_RuntimeError);
    }
  });
}

cpp_function record_commands(list commands) {
  return cpp_function([commands](py::args args, py::kwargs) mutable { commands.append(args); });
}

void producer_admission(dict& g, const fs::path& base) {
  dict manifest("release"_a = "stock", "files"_a = field("kernel.notes", "one"));
  REQUIRE(same(g["boot_identity"](manifest), g["IDENTITY"]));
  dict explicit_id = manifest.attr("copy")();
  explicit_id["boot_identity"] = token('b');
  REQUIRE(text(g["boot_identity"](explicit_id)) == token('b'));
  explicit_id["boot_identity"] = "invalid";
  refuses([&] { g["boot_identity"](explicit_id); });
  const auto cmdline = put(base / "proc/cmdline", "root=UUID=test");
  const object boot = g["trial_boot"], identity = g["IDENTITY"];
  REQUIRE_FALSE(boot().cast<bool>());
  REQUIRE_FALSE(boot(identity).cast<bool>());
  const auto trial = "mmltk_dma=" + text(identity);
  put(cmdline, "root=UUID=test " + trial);
  REQUIRE(boot().cast<bool>());
  REQUIRE(boot(identity).cast<bool>());
  REQUIRE_FALSE(boot(token('b')).cast<bool>());
  put(cmdline, trial + " " + trial);
  REQUIRE(boot().cast<bool>());
  REQUIRE_FALSE(boot(identity).cast<bool>());
  // Service destinations and the peer's /proc identity use actual absolute names.
  g["Path"] = py::module_::import("pathlib").attr("Path");
  refuses([&] { g["baseline"](manifest, "two", false); });
  refuses([&] { g["baseline"](manifest, "one", true); });
  g["baseline"](manifest, "one", false);
  const auto module = base / "nvme_vram";
  const dict producer("abi"_a = 3, "note"_a = io::sha256_text_hex("expected"));
  auto loaded = [&] {
    return g["verified_producer"]("nvme_vram", producer, base);
  };
  auto activate = [&] {
    return g["verified_producer"]("nvme_vram", producer, base, "activate"_a = true);
  };
  REQUIRE(loaded().is_none());
  producer_files(module, "expected", "3");
  list commands;
  g["run"] = record_commands(commands);
  REQUIRE(loaded().equal(producer));
  REQUIRE(activate().equal(producer));
  REQUIRE(commands.empty());
  for (auto [name, value] :
       dict("notes/.note.gnu.build-id"_a = "other", "version"_a = "2", "taint"_a = "OE")) {
    const auto path = module / text(name);
    const auto original = read_text_file(path);
    put(path, text(value));
    REQUIRE(loaded().is_none());
    refuses(activate);
    REQUIRE(commands.empty());
    g["baseline"](manifest, "one", false);
    put(path, original);
  }
  fs::remove_all(module);
  REQUIRE(loaded().is_none());
  REQUIRE(commands.empty());
  g["run"] = cpp_function([commands, module](py::args args, py::kwargs) mutable {
    REQUIRE(args.equal(py::make_tuple("modprobe", "--ignore-install", "nvme_vram")));
    commands.append(args);
    producer_files(module, "expected", "3");
  });
  REQUIRE(activate().equal(producer));
  REQUIRE(commands.size() == 1);
  REQUIRE(loaded().equal(producer));
  REQUIRE(activate().equal(producer));
  REQUIRE(commands.size() == 1);
  fs::remove_all(module);
  g["run"] = cpp_function(
      [](py::args, py::kwargs) { throw std::runtime_error("controlled producer load failure"); });
  refuses(activate, "controlled producer load failure");
  REQUIRE(loaded().is_none());
}

void service_policy(dict& g, const fs::path& base) {
  const auto prefix = base / "package";
  auto lock = load_json(package() / "sources.lock.json");
  REQUIRE(list(lock["optional_service_dropin"])
              .equal(items("/usr/lib/systemd/system/service.d/10-timeout-abort.conf")));
  const auto vendor =
      put(base / "10-timeout-abort.conf", "[Service]\nTimeoutStopFailureMode=abort\n");
  lock["optional_service_dropin"] = field(vendor.string(), digest(vendor));
  put(prefix / "sources.lock.json", dumps(lock));
  const auto source = put(prefix / "recovery.service", "[Service]\nType=oneshot\n");
  const auto unit = put(base / source.filename(), read_text_file(source));
  const auto rule = base / "70-mmltk-capture.rules",
             rule_source = prefix / "host" / rule.filename();
  put(rule_source, read_text_file(package() / "host" / rule.filename()));
  put(rule, read_text_file(rule_source));
  fs::create_directory(prefix / "systemd");
  REQUIRE(g["services"](prefix)[py::cast(fs::path("/etc/udev/rules.d") / rule.filename())]
              .cast<fs::path>() == rule_source);
  dict services;
  services[py::cast(unit)] = source;
  services[py::cast(rule)] = rule_source;
  g["services"] = cpp_function([services](py::object) { return services; });
  dict properties("FragmentPath"_a = unit.string(), "DropInPaths"_a = "");
  const cpp_function systemctl([properties](py::args args) {
    REQUIRE(text(args[0]) == "systemctl");
    REQUIRE(text(args[1]) == "show");
    REQUIRE(text(args[2]) == "-p");
    return text(properties[args[3]]);
  });
  g["run"] = systemctl;
  auto check = [&] {
    g["operative"]("active"_a = false);
  };
  check();
  put(rule, "changed\n");
  refuses(check, "changed service or policy");
  put(rule, read_text_file(rule_source));
  list commands;
  g["run"] = record_commands(commands);
  g["refresh_capture_access"]();
  auto expected = items(py::make_tuple("udevadm", "control", "--reload-rules"));
  for (const std::string product : {"009b", "009c", "009d"})
    expected.append(py::make_tuple("udevadm", "trigger", "--action=change", "--subsystem-match=usb",
                                   "--attr-match=idVendor=0fd9",
                                   "--attr-match=idProduct=" + product, "--settle"));
  REQUIRE(commands.equal(expected));
  g["run"] = systemctl;
  properties["DropInPaths"] = vendor.string();
  check();
  put(vendor, "[Service]\nTimeoutStopFailureMode=kill\n");
  refuses(check, "changed service override");
  properties["DropInPaths"] = (base / "foreign.conf").string();
  refuses(check, "unreviewed service overrides");
  properties["FragmentPath"] = source.string();
  refuses(check, "unexpected service override");
}

void set_stock(dict& g, const dict& fields) {
  g["selection"] = cpp_function([fields] { return fields.attr("copy")(); });
  g["stock_package"] = cpp_function([](dict state) {
    const auto release = text(state["release"]);
    return py::make_tuple("0", release.substr(0, release.find('-')), "200.fc44");
  });
}

fs::path stock_files(const fs::path& base, const std::string& entry, const std::string& release,
                     const std::string& initrd, const std::string& options) {
  const auto boot = base / "boot";
  const auto kernel = "vmlinuz-" + release, image = "initramfs-" + release + ".img";
  for (const auto& name : {kernel, image})
    put(boot / name, name);
  return put(boot / "loader/entries" / (entry + ".conf"),
             "version " + release + "\nlinux /" + kernel + "\ninitrd /" + image + initrd +
                 "\noptions " + options + "\n");
}

struct Peers {
  const object socket = py::module_::import("socket");
  const tuple pair = socket.attr("socketpair")("type"_a = socket.attr("SOCK_SEQPACKET"));
  const object client = pair[0], server = pair[1];
  const cpp_function same_peer{[] { return true; }}, changed_peer{[] { return false; }};

  void send(const dict& value) const { client.attr("send")(py::bytes(dumps(value))); }

  dict receive() const {
    return py::module_::import("json").attr("loads")(client.attr("recv")(1024));
  }
};

void authorization(dict& g) {
  Peers peers;
  const object command = g["run"];
  g["run"] = cpp_function([](py::args args, py::kwargs options) {
    REQUIRE(args.equal(py::make_tuple("pkcheck", "--action-id", "org.mmltk.dma.modify", "--process",
                                      "12,345,6789", "--allow-user-interaction")));
    REQUIRE(options["seconds"].cast<int>() == 90);
    throw std::runtime_error("host authorization denied");
  });
  for (const auto* op : {"install", "restore", "capture"}) {
    REQUIRE_FALSE(g["authorize"](peers.server, dict("action"_a = op), 12, 6789, 345).cast<bool>());
    REQUIRE(peers.receive().equal(dict("action"_a = op, "ok"_a = false, "denied"_a = true,
                                       "error"_a = "host authorization denied")));
  }
  g["run"] = command;
  peers.send(dict());
  refuses([&] { g["acknowledge"](peers.server, dict(), peers.changed_peer); });
  peers.send(dict());
  refuses([&] { g["acknowledge"](peers.server, dict("nonce"_a = "other"), peers.same_peer); });
  peers.client.attr("close")();
  refuses([&] { g["acknowledge"](peers.server, dict(), peers.same_peer); });
}

bool receipt_exists(const fs::path& base, const dict& g, std::string_view suffix) {
  return std::ranges::any_of(
      fs::directory_iterator(base / "receipts" / text(g["BOOT"])),
      [&](const auto& entry) { return entry.path().string().ends_with(suffix); });
}

void unpublished(const fs::path& base) {
  REQUIRE_FALSE(fs::exists(base / "run/verified.json"));
  REQUIRE_FALSE(fs::exists(base / "verify.json"));
}

void confirm_verification(dict& g, const fs::path& base, const dict& staged, bool reject_foreign) {
  const dict request("action"_a = "verify", "nonce"_a = "request", "boot"_a = g["BOOT"],
                     "package"_a = g["IDENTITY"], "v"_a = 2, "session"_a = "", "selection"_a = "");
  g["receipt"]("checking", "operation"_a = "verify", "nonce"_a = request["nonce"],
               "trial"_a = staged["trial"]);
  auto confirm = [&](const Peers& peers) {
    g["confirm_result"](peers.server, request, peers.same_peer, staged);
  };
  if (reject_foreign) {
    unpublished(base);
    Peers lost;
    lost.client.attr("close")();
    refuses([&] { confirm(lost); }, "lost authorized peer");
    unpublished(base);
  }
  Peers peers;
  if (reject_foreign) {
    dict foreign = request.attr("copy")();
    foreign["nonce"] = "foreign";
    peers.send(foreign);
    refuses([&] { confirm(peers); }, "mismatched setup");
    REQUIRE_FALSE(fs::exists(base / "run/verified.json"));
  }
  peers.send(request);
  confirm(peers);
  REQUIRE(load_json(base / "run/verified.json").equal(staged));
  REQUIRE(g["read_receipt"]("verify").equal(staged));
  REQUIRE(fs::remove(base / "checking.json"));
  REQUIRE(same(g["verified_trial"](), staged["trial"]));
}

void capture_transactions(dict& g, const fs::path& base, dict staged) {
  const auto desktop = base / "run/desktop.json", usb = base / "run/usb.json";
  auto no_routes = [&] {
    REQUIRE_FALSE(fs::exists(desktop));
    REQUIRE_FALSE(fs::exists(usb));
  };
  const object identify = g["application_identity"], verify = g["verify"];
  auto check_peer = [&] {
    identify(::getpid(), staged);
  };
  refuses(check_peer, "reviewed native browser host");
  no_routes();
  g["receipt"]("enrolling", "application"_a = token('1'));
  refuses(check_peer);
  g["verify"] = cpp_function([](dict prior) { return prior; });
  g["application_identity"] =
      cpp_function([](int, dict) { return py::make_tuple(token('1'), token('2')); });
  staged.attr("update")(
      "selection"_a = "selected", "driver"_a = "driver", "unlock"_a = false,
      "devices"_a = dict("pci"_a = dict("uuid"_a = "gpu", "bar_start"_a = 1, "bar_bytes"_a = 2,
                                        "domain"_a = "none")),
      "producers"_a = dict("usb_vram"_a = dict("note"_a = "usb", "uapi"_a = "abi")));
  g["commit_receipt"](staged);
  g["publish"](base / "run/verified.json", dumps(staged));
  auto physical = [&](const std::string& route) {
    dict identity(
        "package"_a = g["IDENTITY"], "boot"_a = g["BOOT"], "trial"_a = "trial", "route"_a = route,
        "application"_a = token('1'), "runtime"_a = token('2'), "gpu_uuid"_a = "gpu",
        "pci"_a = "pci", "producer"_a = (route == "Usb" ? "usb/abi" : "driver"),
        "topology"_a = "pci:1:2:none", "consumers"_a = "native", "negotiated_format"_a = "1080p120",
        "graphics_session"_a = "session", "unlock"_a = false);
    return dict("identity"_a = identity, "installed"_a = true, "physical_transfer"_a = true,
                "visible"_a = true, "final_release"_a = true, "exact_result"_a = true,
                "all_consumers"_a = true, "fixture_only"_a = false,
                "explicit_raw_authority"_a = false, "unlock_boot_verified"_a = false);
  };

  struct Capture {
    dict request, intent;
    fs::path proof, marker;
  };

  auto start = [&](const char* route) {
    dict request("action"_a = "capture", "nonce"_a = uuid(g), "boot"_a = g["BOOT"],
                 "package"_a = g["IDENTITY"], "v"_a = 2, "session"_a = "session",
                 "selection"_a = "selected", "route"_a = route);
    auto claim = [&] {
      g["claim_request"](request, 12, 1000, 456);
    };
    claim();
    refuses(claim, "replayed");
    dict intent = g["begin_capture"](request, 12, 1000, 456);
    const tuple paths = g["capture_paths"](route);
    Capture capture{request, intent, paths[0].cast<fs::path>(), paths[1].cast<fs::path>()};
    REQUIRE(fs::exists(capture.marker));
    REQUIRE_FALSE(fs::exists(capture.proof));
    return capture;
  };
  auto complete = [&](const Peers& peers, const Capture& capture, const cpp_function& peer,
                      const dict& data) {
    g["complete_capture"](peers.server, capture.request, peer, capture.intent, data, 12);
  };
  auto proof = [](const Capture& capture, const dict& data) {
    return dict("nonce"_a = capture.request["nonce"], "evidence"_a = data);
  };
  for (const auto* route : {"Desktop", "Usb"}) {
    const auto capture = start(route);
    const auto data = physical(route);
    REQUIRE(g["check_capture"](capture.request, data, 12).cast<fs::path>() == capture.proof);
    Peers peers;
    peers.send(capture.request);
    g["confirm_result"](peers.server, capture.request, peers.same_peer, dict("evidence"_a = data));
    peers.send(capture.request);
    complete(peers, capture, peers.same_peer, data);
    REQUIRE(peers.receive()["complete"].cast<bool>());
    REQUIRE_FALSE(fs::exists(capture.marker));
    REQUIRE(load_json(capture.proof).equal(proof(capture, data)));
  }
  const auto independent = read_text_file(desktop);
  const auto pending = start("Usb");
  const auto data = physical("Usb");
  for (const auto* key :
       {"application", "runtime", "boot", "graphics_session", "producer", "gpu_uuid", "topology"}) {
    dict bad = data.attr("copy")();
    bad["identity"] = data["identity"].attr("copy")();
    bad["identity"][key] = "changed";
    refuses([&] { g["check_capture"](pending.request, bad, 12); });
  }
  dict fixture = data.attr("copy")();
  fixture["fixture_only"] = true;
  refuses([&] { g["check_capture"](pending.request, fixture, 12); });
  auto recover = [&](const Capture& capture) {
    g["recover_capture"]();
    REQUIRE_FALSE(fs::exists(capture.marker));
    REQUIRE_FALSE(fs::exists(capture.proof));
  };
  recover(pending);
  enum class Fault {
    BeforeWrite,
    AfterWrite,
    LostCompletion,
    ChangedPeer
  };
  for (auto fault :
       {Fault::BeforeWrite, Fault::AfterWrite, Fault::LostCompletion, Fault::ChangedPeer}) {
    const auto capture = start("Usb");
    if (fault == Fault::AfterWrite)
      g["publish"](capture.proof, dumps(proof(capture, data)));
    if (fault == Fault::LostCompletion || fault == Fault::ChangedPeer) {
      Peers peers;
      if (fault == Fault::LostCompletion) {
        peers.client.attr("shutdown")(peers.socket.attr("SHUT_WR"));
        refuses([&] { complete(peers, capture, peers.same_peer, data); }, "lost authorized peer");
        REQUIRE(peers.receive()["complete"].cast<bool>());
        REQUIRE(fs::exists(capture.proof));
      } else
        refuses([&] { complete(peers, capture, peers.changed_peer, data); },
                "capture request changed");
    }
    REQUIRE(fs::exists(capture.marker));
    recover(capture);
    REQUIRE(read_text_file(desktop) == independent);
    REQUIRE(text(g["verified_trial"]()) == "trial");
  }
  g["verify"] = verify;
  g["application_identity"] = identify;
  for (const auto& file : {desktop, usb})
    g["publish"](file, "{}");
  g["revoke"]();
  no_routes();
}

TEST_CASE("DMA transactions recover only their own files, replies and boot", "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check", "host/verify", "host/restore"});
    const CallbackScope callbacks{g};
    const auto entry = base / "entry", arming = base / "arming.json";
    g["TRIAL_ENTRY"] = entry;
    if (::getuid() != 0)
      g["trusted"] = cpp_function([base](object path) {
        REQUIRE(path.attr("is_relative_to")(base).cast<bool>());
        REQUIRE_FALSE(path.attr("is_symlink")().cast<bool>());
        return path.attr("lstat")();
      });
    producer_admission(g, base);
    service_policy(g, base);
    const auto machine = put(base / "machine-id", std::string(32, 'a'));
    const std::string release = "7.3.6-200.fc44.x86_64";
    const auto saved = read_text_file(machine) + "-" + release;
    dict fields("saved_entry"_a = saved);
    set_stock(g, fields);
    const auto bls = stock_files(base, saved, release, " $tuned_initrd",
                                 "root=UUID=abc ro rootflags=subvol=root quiet $tuned_params");
    const auto stock_text = read_text_file(bls);
    const object stock = g["stock"];
    const dict state = stock();
    REQUIRE(text(state["options"]) == "root=UUID=abc ro rootflags=subvol=root quiet");
    REQUIRE(py::len(state["files"]) == 3);
    REQUIRE(text(state["files"][str(bls.string())]) == digest(bls));
    fields.attr("update")("tuned_params"_a = "", "tuned_initrd"_a = "");
    REQUIRE(stock().equal(state));
    for (const auto* key : {"tuned_initrd", "tuned_params"}) {
      fields[key] = "/foreign";
      refuses(stock, "unsupported nonempty");
      fields[key] = "";
    }
    fields["saved_entry"] = saved + "-storage-recovery";
    REQUIRE(stock().equal(state));
    refuses([&] { g["stock_entry"](fields["saved_entry"]); }, "ordinary Fedora stock release");
    fields["saved_entry"] = saved;
    for (const auto* value : {"$unknown", "optimize_storage_recovery=1", "optimize_dma_test=1",
                              "gpu_unlock.targets=1"}) {
      put(bls, changed(stock_text, "$tuned_params", value));
      refuses(stock);
    }
    put(bls, changed(stock_text, "$tuned_initrd", "/second.img"));
    refuses(stock, "matching stock image");
    put(bls, stock_text);
    REQUIRE(stock().equal(state));
    g["trial_boot"] = trial_boot(false);
    auto transaction = [&] {
      return g["transaction"]("install-started", items(entry), "stock"_a = state);
    };
    put(entry, "");
    refuses(transaction);
    fs::remove(entry);
    const dict record = transaction();
    auto inspect = [&] {
      return g["inspection"](true);
    };
    refuses(inspect, "partial installation");
    g["place"](record, entry, cpp_function([](const fs::path& path) { put(path, "trial"); }));
    g["place"](transaction(), entry,
               cpp_function([](object) { FAIL("retry prepared an owned entry"); }));
    REQUIRE(same(g["restore"]()["stock"], state));
    const dict owned = record["owned"][str(entry.string())];
    const object receipt = g["receipt"], read_receipt = g["read_receipt"];
    receipt("install", "stock"_a = state, "files"_a = field(entry.string(), owned["sha256"]));
    auto pending = [&](const char* nonce) {
      receipt("trial-pending", "nonce"_a = nonce, "entry"_a = owned, "stock"_a = state);
      receipt("arming", "nonce"_a = nonce);
      fields["next_entry"] = g["TRIAL"];
    };
    receipt("enrolling");
    const object verify_files = g["verify_files"], preflight = g["preflight"];
    const cpp_function fixture_stock([state](bool) { return state; });
    auto inspected_state = [&] {
      g["preflight"] = fixture_stock;
      g["verify_files"] = ignore();
      auto result = inspect();
      g["verify_files"] = verify_files;
      g["preflight"] = preflight;
      return result;
    };
    dict checked = inspected_state();
    REQUIRE(checked["installed"].cast<bool>());
    REQUIRE(checked["reboot_required"].cast<bool>());
    REQUIRE_FALSE(checked["trial"].cast<bool>());
    REQUIRE_FALSE(checked["armed"].cast<bool>());
    pending("failed-arm");
    const auto original = base / "owned";
    fs::rename(entry, original);
    put(entry, "foreign");
    refuses(transaction);
    refuses(g["restore_selection"], "foreign DMA entry file");
    REQUIRE(same(fields["next_entry"], g["TRIAL"]));
    REQUIRE(fs::exists(arming));
    fs::remove(entry);
    fs::rename(original, entry);
    const list args = state["options"].attr("split")();
    const object running = g["running_stock"];
    refuses([&] { running(state, release, args.attr("__add__")(items("optimize_dma_test=1"))); });
    refuses([&] { running(state, "other", args); });
    running(state, release, args);
    authorization(g);
    g["run"] = cpp_function([](py::args command, py::kwargs) {
      REQUIRE(text(command[0]) == "journalctl");
      return "journal";
    });
    g["preserve_crash_evidence"] = ignore();
    const dict before = fields.attr("copy")();
    for (const auto* outcome : {"timeout", "running", "failed"}) {
      receipt("fixture", "trial"_a = "trial", "outcome"_a = outcome);
      g["failed"](outcome);
      REQUIRE(text(read_receipt("recovery")["reason"]) == outcome);
      REQUIRE(fields.equal(before));
      REQUIRE_FALSE(fs::exists(arming));
      REQUIRE_FALSE(fs::exists(base / "closed.json"));
    }
    REQUIRE(receipt_exists(base, g, "-kernel-0.txt"));
    fields.attr("pop")("next_entry");
    pending("trial");
    receipt("trial", "nonce"_a = "trial", "stock"_a = state, "reboot_required"_a = true);
    REQUIRE(fs::remove(arming));
    checked = inspected_state();
    REQUIRE(checked["armed"].cast<bool>());
    REQUIRE(checked["reboot_required"].cast<bool>());
    REQUIRE_FALSE(checked["verified"].cast<bool>());
    fields.attr("pop")("next_entry");
    g["BOOT"] = "booted-trial";
    g["trial_boot"] = trial_boot(true);
    receipt("active", "nonce"_a = "trial");
    REQUIRE(text(g["current_trial"]()["nonce"]) == "trial");
    checked = inspected_state();
    REQUIRE(checked["trial"].cast<bool>());
    REQUIRE_FALSE(checked["reboot_required"].cast<bool>());
    REQUIRE_FALSE(checked["verified"].cast<bool>());
    const dict staged = g["prepare_receipt"]("verify", "trial"_a = "trial", "desktop"_a = true);
    confirm_verification(g, base, staged, true);
    g["verify_files"] = ignore();
    receipt("enrolling");
    checked = inspect();
    REQUIRE(checked["verified"].cast<bool>());
    REQUIRE(checked["installed"].cast<bool>());
    REQUIRE_FALSE(checked["qualified"].cast<bool>());
    REQUIRE_FALSE(checked["application_enrolled"].cast<bool>());
    receipt("active", "nonce"_a = "different");
    refuses(inspect, "stale live verification");
    receipt("active", "nonce"_a = "trial");
    g["verify_files"] = verify_files;
    capture_transactions(g, base, staged);
    g["BOOT"] = "returned";
    refuses(g["current_trial"], "stale DMA activation");
    g["trial_boot"] = trial_boot(false);
    g["health"] = ignore();
    g["running_stock"] = cpp_function(
        [running, release, args](dict observed, py::args) { running(observed, release, args); });
    g["recover"]();
    const dict returned = read_receipt("returned");
    REQUIRE_FALSE(returned.contains("direct_root_pid"));
    REQUIRE(same(returned["stock"], state));
    REQUIRE_FALSE(fs::exists(base / "run/verified.json"));
    REQUIRE_FALSE(read_receipt("boot-health")["dma_boot"].cast<bool>());
    REQUIRE(text(fields["saved_entry"]) == saved);
    REQUIRE_FALSE(fields.contains("next_entry"));
    REQUIRE(receipt_exists(base, g, "-kernel--1.txt"));
    g["preflight"] = fixture_stock;
    g["verify_files"] = ignore();
    REQUIRE_FALSE(inspect()["restored"].cast<bool>());
    g["trial_boot"] = trial_boot(true);
    REQUIRE(g["restore"]()["reboot_required"].cast<bool>());
    REQUIRE(inspect()["reboot_required"].cast<bool>());
  });
}

TEST_CASE("DMA live verification binds the observed GPU topology to the reviewed deployment",
          "[dma_package]") {
  isolated([](const fs::path& base) {
    GpuInventory gpu(base);
    auto& g = gpu.g;
    const CallbackScope callbacks{g};
    auto& manifest = gpu.manifest;
    const auto lock_file = gpu.prefix / "sources.lock.json";
    fs::copy_file(package() / "sources.lock.json", lock_file);
    const auto lock = load_json(lock_file);
    manifest.attr("update")("release"_a = "trial", "modules"_a = dict(), "producers"_a = dict(),
                            "selection"_a = "selected");
    manifest["driver"]["version"] = lock["sources"]["exporter"]["version"];
    manifest["files"]["io_uring.h"] = digest(package() / "uapi/linux/io_uring.h");
    const dict producers = lock["producers"];
    for (auto [name, spec] : producers) {
      const auto sha = digest(package() / text(spec["uapi"]));
      manifest["files"][spec["uapi"]] = sha;
      manifest["producers"][name] =
          dict("abi"_a = spec["abi"], "uapi"_a = sha, "note"_a = io::sha256_text_hex(text(name)));
    }
    g["package_integrity"] = cpp_function([manifest] { return manifest; });
    g["operative"] = ignore();
    g["verify_installed_module"] = ignore();
    g["stock"] = cpp_function([] { return dict(); });
    g["receipt"]("install-started", "paths"_a = list());
    g["receipt"]("install", "stock"_a = g["stock"](), "files"_a = dict());
    g["current_trial"] = cpp_function([] { return dict("nonce"_a = "trial"); });
    g["health"] = ignore();
    const auto modules = base / "sys/module", parameters = modules / "nvidia_drm/parameters";
    fs::create_directories(modules / "nvidia_uvm");
    const object publish = g["publish"];
    publish(parameters / "peer_vidmem_dmabuf", "Y");
    publish(parameters / "peer_vidmem_target", std::string(first) + "," + second);
    put(gpu.pci / first / "resource", "0 0 0\n100000000 1ffffffff 0\n");
    put(gpu.pci / second / "resource", "0 0 0\n200000000 27fffffff 0\n");
    const auto domain = gpu.pci / second / "iommu_group/type";
    publish(domain, "identity");
    list loaded;
    g["run"] = cpp_function([loaded, publish, modules, producers](const std::string& command,
                                                                  const std::string& option,
                                                                  const std::string& name) mutable {
      REQUIRE(command == "modprobe");
      REQUIRE(option == "--ignore-install");
      loaded.append(name);
      publish(modules / name / "notes/.note.gnu.build-id", name);
      publish(modules / name / "version", text(producers[str(name)]["abi"]));
      publish(modules / name / "taint", "O");
    });
    const auto reviewed = read_text_file(gpu.information);
    g["verify_boot"] = cpp_function([manifest, file = gpu.information](dict checked) {
      REQUIRE(checked.equal(manifest));
      put(file, "GPU UUID: GPU-2\n");
      return "notes";
    });
    REQUIRE(g["verify_files"]().equal(manifest));
    refuses(g["verify"], "changed or ambiguous physical GPU identity");
    REQUIRE(loaded.empty());
    unpublished(base);
    REQUIRE_FALSE(receipt_exists(base, g, "-verify.json"));
    refuses(g["verify_files"], "changed or ambiguous physical GPU identity");
    put(gpu.information, reviewed);
    g["verify_boot"] = cpp_function([](dict) { return "notes"; });
    const dict staged = g["verify"]();
    dict devices;
    devices[first] = dict("uuid"_a = "GPU-0", "bar_start"_a = 0x100000000ULL,
                          "bar_bytes"_a = 0x100000000ULL, "domain"_a = "none");
    devices[second] = dict("uuid"_a = "GPU-1", "bar_start"_a = 0x200000000ULL,
                           "bar_bytes"_a = 0x80000000ULL, "domain"_a = "identity");
    REQUIRE(same(staged["devices"], devices));
    REQUIRE(same(staged["producers"], manifest["producers"]));
    const object sorted = py::module_::import("builtins").attr("sorted");
    REQUIRE(sorted(loaded).equal(sorted(manifest["producers"])));
    unpublished(base);
    confirm_verification(g, base, staged, false);
    const dict previous = g["read_receipt"]("verify");
    loaded.attr("clear")();
    auto verify = [&] {
      return g["verify"](previous);
    };
    REQUIRE(same(verify()["devices"], staged["devices"]));
    put(domain, "none");
    refuses(verify, "live verification changed: devices");
    put(domain, "DMA");
    refuses(verify, "unverified translated IOMMU path");
    put(domain, "identity");
    fs::remove_all(modules / "usb_vram");
    refuses(verify, "live verification changed: producers");
    REQUIRE(loaded.empty());
    REQUIRE(load_json(base / "run/verified.json").equal(previous));
    REQUIRE(previous.equal(staged));
  });
}

void fedora_install(const fs::path& fixture, const dict& newer) {
  auto g = host(fixture, {"host/check", "host/verify", "host/install"});
  put(fixture / "proc/cmdline", text(newer["options"]));
  const dict manifest("release"_a = "7.3.10-mmltk-test", "boot_identity"_a = token('c'),
                      "driver"_a = dict("pci"_a = items(first, second)));
  const auto entry = fixture / "boot/mmltk-dma.conf";
  for (const auto* name : {"records", "boot", "usr/lib/modules"})
    fs::create_directories(fixture / name);
  g["BASE"] = fixture / "records";
  g["TRIAL_ENTRY"] = entry;
  g["IDENTITY"] = token('d');
  g["preflight"] = cpp_function([newer] { return newer; });
  g["stock"] = g["preflight"];
  g["verify_gpu_targets"] = ignore();
  g["selection"] = cpp_function([] { return dict(); });
  g["run"] = cpp_function([](py::args, py::kwargs) { return ""; });
  stage_install(g, manifest);
  const dict installed = g["install"]();
  const list options = str(option_line(read_text_file(entry), "options ")).attr("split")();
  for (auto word : newer["options"].attr("split")())
    REQUIRE(options.contains(word));
  REQUIRE(options.contains("mmltk_dma=" + text(manifest["boot_identity"])));
  REQUIRE(options.contains("nvidia-drm.peer_vidmem_dmabuf=1"));
  REQUIRE(options.contains("nvidia-drm.peer_vidmem_target=0000:01:00.0,0000:08:00.0"));
  REQUIRE(options.contains("oops=panic"));
  REQUIRE(options.contains("panic=30"));
  REQUIRE(options.attr("count")("mitigations=off").cast<int>() == 1);
  for (auto word : options) {
    REQUIRE_FALSE(text(word).starts_with("gpu_unlock."));
    REQUIRE_FALSE(text(word).starts_with("panic_on_oops="));
  }
  REQUIRE(installed["reboot_required"].cast<bool>());
}

[[noreturn]] void assertion_error(const char* reason) {
  PyErr_SetString(PyExc_AssertionError, reason);
  throw py::error_already_set();
}

TEST_CASE(
    "kernel maintenance selects complete stock entries and persists recoverable boot ownership",
    "[dma_package]") {
  isolated([](const fs::path& base) {
    auto g = host(base, {"host/check", "host/verify", "host/install", "host/restore"});
    const auto machine = put(base / "machine-id", std::string(32, 'b'));
    const auto entry = g["TRIAL_ENTRY"].cast<fs::path>();
    const auto trial = text(g["TRIAL"]);
    g["trusted"] = trust_fixture();
    dict fields("saved_entry"_a = trial);
    set_stock(g, fields);
    auto ordinary = [&](const std::string& version) {
      const auto release = version + "-200.fc44.x86_64",
                 name = read_text_file(machine) + "-" + release;
      stock_files(base, name, release, "", "root=UUID=test ro rootflags=subvol=root");
      return g["stock_entry"](name);
    };
    const dict older = ordinary("7.3.9"), newer = ordinary("7.3.10");
    REQUIRE(same(tuple(g["latest_stock"]())[0], newer));
    const dict broken = ordinary("7.3.11");
    fs::remove(base / "boot" / ("initramfs-" + text(broken["release"]) + ".img"));
    put(entry.parent_path() / (text(newer["entry"]) + "-dma-test.conf"), "diagnostic");
    const tuple selected = g["latest_stock"]();
    REQUIRE(same(selected[0], newer));
    REQUIRE(py::len(selected[1]) == 2);
    fedora_install(base / "install-fixture", newer);
    put(entry, "candidate");
    g["receipt"]("install-started", "stock"_a = newer, "paths"_a = items(entry.string()),
                 "owned"_a = field(entry.string(), g["fingerprint"](entry)));
    g["verify_files"] = cpp_function([newer] { return dict("release"_a = newer["release"]); });
    g["trial_boot"] = trial_boot(false);
    auto command = [&](bool fail) {
      g["run"] = cpp_function([fields, trial, fail](py::args args, py::kwargs) {
        if (fail && args.equal(py::make_tuple("grub2-set-default", trial)))
          throw std::runtime_error("controlled default failure");
        if (text(args[0]) != "grub2-set-default")
          assertion_error("unexpected command");
        fields["saved_entry"] = args[1];
        return "";
      });
    };
    command(false);
    g["activate_default"](older);
    const object read_receipt = g["read_receipt"];
    const auto nonce = text(read_receipt("default")["nonce"]);
    const auto pending = base / "default-pending.json", live = base / "run/verified.json";
    REQUIRE(text(fields["saved_entry"]) == trial);
    REQUIRE_FALSE(fs::exists(pending));
    REQUIRE_FALSE(fs::exists(live));
    g["trial_boot"] = trial_boot(true);
    for (const auto* id : {"first-custom-boot", "second-custom-boot"}) {
      g["BOOT"] = id;
      REQUIRE(text(g["current_trial"]()["nonce"]) == nonce);
      REQUIRE(text(read_receipt("active")["boot"]) == id);
      REQUIRE_FALSE(fs::exists(live));
      if (std::string_view(id) == "first-custom-boot")
        g["publish"](live, "{}");
    }
    g["verify_boot"] = ignore();
    g["recover"]();
    g["failed"]("device unavailable");
    REQUIRE(text(fields["saved_entry"]) == trial);
    REQUIRE_FALSE(fs::exists(base / "closed.json"));
    REQUIRE(read_receipt("boot-health")["runtime_qualified"].ptr() == Py_False);
    REQUIRE_FALSE(fs::exists(base / "verify.json"));
    fields["next_entry"] = "foreign";
    refuses(g["restore_selection"], {}, PyExc_RuntimeError);
    REQUIRE(text(fields["next_entry"]) == "foreign");
    fields.attr("pop")("next_entry");
    REQUIRE(g["restore_selection"]().equal(older));
    REQUIRE(same(fields["saved_entry"], older["entry"]));
    fs::remove(base / "default.json");
    command(true);
    refuses([&] { g["activate_default"](older); }, "controlled default failure",
            PyExc_RuntimeError);
    REQUIRE(same(fields["saved_entry"], older["entry"]));
    REQUIRE(fs::exists(pending));
  });
}

std::set<std::string> entries(const fs::path& directory, std::string_view extension = {}) {
  std::set<std::string> names;
  for (const auto& entry : fs::directory_iterator(directory)) {
    if (extension.empty())
      names.insert(entry.path().filename().string());
    else if (entry.path().extension() == extension)
      names.insert(entry.path().stem().string());
  }
  return names;
}

dict upgrade(const fs::path& base) {
  auto g = host(base, {"host/upgrade"});
  g["BASE"] = base / "state";
  g["MAINTENANCE"] = base / "state/maintenance";
  g["trusted"] = trust_fixture();
  return g;
}

void maintain_stock(const fs::path& base) {
  auto g = upgrade(base);
  const auto boot = base / "boot", bls = boot / "loader/entries",
             maintenance = base / "state/maintenance";
  const auto machine = put(base / "machine-id", std::string(32, 'c'));
  const std::string older = "7.3.6-200.fc44.x86_64", stable = "7.3.9-200.fc44.x86_64",
                    candidate = "7.3.9-200.fc44.mmltk.test.x86_64";
  const auto entry = read_text_file(machine) + "-" + stable;
  put(bls / (entry + ".conf"), "stable");
  put(bls / "mmltk-dma.conf", "version " + candidate + "\n");
  const std::array obsolete{boot / ("vmlinuz-" + older), boot / "initramfs-0-rescue-test.img",
                            boot / "tmpabcdefgh",
                            bls / (read_text_file(machine) + "-0-rescue.conf")};
  for (const auto& path : obsolete)
    put(path, path.filename().string());
  for (const auto& release : {stable, candidate})
    put(boot / ("vmlinuz-" + release), release);
  put(boot / "notes.txt", "retained");
  auto prune = [&] {
    return g["prune_boot"](dict("release"_a = stable, "entry"_a = entry));
  };
  g["selection"] = cpp_function([] { return dict("saved_entry"_a = "foreign"); });
  refuses(prune, "selected boot entry", PyExc_RuntimeError);
  for (const auto& path : obsolete)
    REQUIRE(fs::exists(path));
  g["selection"] = cpp_function([entry] { return dict("saved_entry"_a = entry); });
  const list archived = prune();
  REQUIRE(archived.size() == obsolete.size());
  for (const auto& path : obsolete)
    REQUIRE_FALSE(fs::exists(path));
  REQUIRE(entries(bls, ".conf") == std::set<std::string>{entry, "mmltk-dma"});
  REQUIRE(read_text_file(boot / "notes.txt") == "retained");
  for (auto record : archived)
    REQUIRE(digest(text(record["backup"])) == text(record["sha256"]));
  REQUIRE(prune().equal(list()));
  const auto source = boot / ("vmlinuz-" + stable), copied = base / "copied";
  const auto checksum = digest(source);
  auto copy = [&](const fs::path& to) {
    g["copy_verified"](source, to, checksum);
  };
  copy(copied);
  const auto inode = mmltk::testsupport::file_status(copied).st_ino;
  copy(copied);
  REQUIRE(mmltk::testsupport::file_status(copied).st_ino == inode);
  const auto before = entries(base);
  try {
    const ScopedAttribute partial(
        g["shutil"], "copyfileobj", cpp_function([](object, object stream) {
          stream.attr("write")(py::bytes("partial"));
          PyErr_SetObject(PyExc_OSError, py::make_tuple(28, "controlled full filesystem").ptr());
          throw py::error_already_set();
        }));
    copy(base / "failed");
    FAIL("incomplete copy was accepted");
  } catch (const py::error_already_set& error) {
    if (!error.matches(PyExc_OSError))
      throw;
    REQUIRE(error.value().attr("errno").cast<int>() == 28);
  }
  REQUIRE(entries(base) == before);
  g["maintenance_command"] = cpp_function([maintenance](py::args args, py::kwargs) {
    REQUIRE(text(args[0]) == "dnf5");
    REQUIRE(args.contains("--setopt=keepcache=1"));
    const auto start = args.attr("index")("install").cast<std::size_t>() + 1;
    for (auto i = start; i < args.size(); ++i) {
      const fs::path path = text(args[i]);
      REQUIRE(path.parent_path().parent_path() == maintenance);
      REQUIRE(fs::remove(path));
    }
  });
  g["install_updates"](items(source));
  REQUIRE(digest(source) == checksum);
  auto kmod = [&](const std::string& version) {
    return base / "stock-kmods" / ("kmod-nvidia-" + version + ".rpm");
  };
  for (const auto& release : {older, stable})
    put(kmod(release), "");
  const object run = g["run"];
  dict request("kernel"_a = dict("release"_a = stable));
  auto modules = [&](const std::string& installed) {
    g["run"] = cpp_function([installed](py::args args, py::kwargs) {
      const auto last = text(args[args.size() - 1]);
      return last == "kernel-core" ? installed : fs::path(last).stem().string();
    });
    return g["stock_kmods"](base, request);
  };
  REQUIRE(py::len(modules(older)) == 2);
  REQUIRE(modules(stable).equal(items(kmod(stable))));
  g["run"] = run;
  const auto downloaded = put(base / "same-version.rpm", "another repository signature");
  g["stable_options"] = cpp_function([] { return list(); });
  list locations;
  g["maintenance_command"] =
      cpp_function([locations, source, downloaded](py::args args, py::kwargs) mutable {
        if (text(args[0]) == "dnf5")
          return "http://insecure/package\nhttps://first/package\nhttps://original/package\n";
        REQUIRE(text(args[0]) == "curl");
        REQUIRE(args.contains("=https"));
        const auto url = text(args[args.size() - 1]);
        locations.append(url);
        put(downloaded, url == "https://original/package" ? read_text_file(source) : "other bytes");
        return "";
      });
  const object recover = g["recover_rpm_identity"];
  recover(downloaded, checksum);
  REQUIRE(read_text_file(downloaded) == read_text_file(source));
  REQUIRE(locations.equal(items("https://first/package", "https://original/package")));
  locations.attr("clear")();
  recover(downloaded, checksum);
  REQUIRE(locations.empty());
  refuses([&] { recover(downloaded, token('0')); }, "original package bytes unavailable",
          PyExc_RuntimeError);
  const auto backup = put(base / "original-entry",
                          "title Fedora\noptions root=UUID=test ro rootflags=subvol=root\n");
  const auto expected =
      "title Fedora (mmltk recovery)\noptions root=UUID=test ro rootflags=subvolid=123\n";
  const auto recovery = put(bls / "recovered.conf", "replaced during package update");
  const auto original_image = put(base / "original-image", "verified image"),
             restored = put(boot / "restore-image", "partial");
  auto saved = [](const fs::path& file) {
    return dict("path"_a = file.string(), "sha256"_a = digest(file));
  };
  dict files;
  files[str(recovery.string())] = saved(backup);
  files[str(restored.string())] = saved(original_image);
  dict stock("options"_a = "root=UUID=test ro rootflags=subvol=root");
  dict record("entry"_a = "recovered", "original"_a = stock, "subvolume"_a = "123",
              "entry_sha256"_a = io::sha256_text_hex(expected), "boot_files"_a = files);
  g["check_recovery"] = ignore();
  g["run"] = cpp_function([](py::args, py::kwargs) { return ""; });
  g["restore_recovery_images"](record);
  REQUIRE(read_text_file(recovery) == expected);
  REQUIRE(read_text_file(restored) == read_text_file(original_image));
  stock["release"] = stable;
  record["request"] = token('d');
  request["driver"] = dict("version"_a = "620.85.02");
  list checked;
  g["stock_package"] = cpp_function([stock, checked](dict value) mutable {
    REQUIRE(value.equal(stock));
    checked.append("root");
  });
  g["stock_modules"] = cpp_function([stock, request, checked](dict value, str driver) mutable {
    REQUIRE(value.equal(stock));
    REQUIRE(same(driver, request["driver"]["version"]));
    checked.append("modules");
  });
  g["latest_stock"] = cpp_function([recovery, backup, stock] {
    if (read_text_file(recovery) != read_text_file(backup))
      assertion_error("foreign stock entry");
    return py::make_tuple(stock, list());
  });
  auto updated = [&] {
    return g["updated_stock"](record, request);
  };
  REQUIRE(updated().equal(stock));
  REQUIRE(checked.equal(items("root", "modules")));
  put(recovery, "foreign");
  refuses(updated, "foreign stock entry", PyExc_AssertionError);
  REQUIRE(read_text_file(recovery) == "foreign");
  REQUIRE(checked.equal(items("root", "modules")));
  g["restore_recovery_images"](record);
  g["stock_modules"] =
      cpp_function([](py::args) { throw std::runtime_error("controlled module mismatch"); });
  refuses(updated, "controlled module mismatch", PyExc_RuntimeError);
  REQUIRE(read_text_file(recovery) == expected);
  const dict pending("directory"_a = base.string(), "request_sha256"_a = record["request"]);
  g["publish"](maintenance / "pending.json", dumps(pending));
  g["publish"](maintenance / "recovery.json", dumps(record));
  g["configure_boot_policy"] = ignore();
  g["refresh_container_devices"] = ignore();
  g["root_subvolume"] = cpp_function([](object) { return "1"; });
  const object read_ready = g["read_ready"];
  g["read_ready"] = ignore();
  g["load_request"] = cpp_function(
      [record, base, request](object id, bool repair) {
        REQUIRE(same(id, record["request"]));
        REQUIRE(repair);
        return py::make_tuple(base, request);
      },
      py::arg("identity"), py::arg("repair") = false);
  REQUIRE(g["prepare"]().equal(dict("directory"_a = base.string(), "resumed"_a = true)));
  REQUIRE(read_text_file(recovery) == expected);
  g["read_ready"] = read_ready;
  put(maintenance / "ready.json",
      dumps(dict("kernel"_a = g["os"].attr("uname")().attr("release"), "package"_a = token('a'),
                 "boot_identity"_a = token('b'), "reboot_required"_a = true)));
  g["trial_boot"] = cpp_function([](const std::string& id) { return id == token('b'); });
  REQUIRE(read_ready()["reboot_required"].ptr() == Py_False);
  g["trial_boot"] = trial_boot(false);
  REQUIRE(read_ready()["reboot_required"].ptr() == Py_True);
}

void upgrade_enrollment(const fs::path& base, bool closed) {
  auto g = upgrade(base);
  const CallbackScope callbacks{g};
  const auto records = base / "state", prefix = base / "installed", source = base / "candidate";
  fs::create_directories(records);
  auto deployment = [](const fs::path& directory, const char* target, bool bound) {
    put(directory / "package-files.txt", "sources.lock.json\n");
    const auto lock = digest(
        put(directory / "sources.lock.json", dumps(dict("optional_service_dropin"_a = dict()))));
    fs::copy_file(package() / "gpu-unlock.lock.json", directory / "gpu-unlock.lock.json");
    dict sources("sources.lock.json"_a = lock, "builder"_a = token('a'),
                 "development"_a = token('b'));
    if (bound) {
      const auto devices = field(target, dict("device"_a = "0x2203", "uuid"_a = "GPU-1"));
      sources["deployment"] =
          digest(put(directory / "deployment.json",
                     dumps(dict("platform"_a = "fedora", "devices"_a = devices))));
    }
    dict files;
    for (const auto& file : fs::directory_iterator(directory))
      files[str(file.path().filename().string())] = digest(file.path());
    const dict manifest("schema"_a = 1, "driver"_a = dict("abi"_a = 1, "pci"_a = items(target)),
                        "sources"_a = sources, "files"_a = files,
                        "selection"_a = io::sha256_text_hex(lock));
    return digest(put(directory / "manifest.json", dumps(manifest)));
  };
  const auto* target = "0000:02:00.0";
  const auto previous = deployment(prefix, first, closed),
             candidate = deployment(source, target, true);
  const auto pci = base / "pci", gpu = base / "gpus";
  gpu_files(pci / target, gpu / target / "information", "0x2203", "GPU-1");
  const auto entry = put(base / "mmltk-dma.conf", "owned boot");
  g.attr("update")("PREFIX"_a = prefix, "TRIAL_ENTRY"_a = entry, "IDENTITY"_a = previous,
                   "BOOT"_a = "same-boot", "OS_RELEASE"_a = dict("ID"_a = "fedora"));
  const object targets = g["verify_gpu_targets"], receipt = g["receipt"],
               read_receipt = g["read_receipt"];
  g["verify_gpu_targets"] =
      cpp_function([targets, pci, gpu](dict manifest) { return targets(manifest, pci, gpu); });
  g["services"] = cpp_function([](object) { return dict(); });
  g["run"] = cpp_function([](py::args args, py::kwargs) {
    const auto op = text(args[1]);
    return op == "is-active" ? "active" : op == "is-enabled" ? "enabled" : "";
  });
  g["refresh_capture_access"] = ignore();
  receipt("install-started", "owned"_a = field(entry.string(), g["fingerprint"](entry)));
  receipt("trial-pending", "nonce"_a = "current-trial");
  if (closed)
    receipt("closed", "nonce"_a = "earlier-trial");
  g["restore_system"] = cpp_function([receipt, read_receipt] {
    receipt("closed", "nonce"_a = read_receipt("trial-pending")["nonce"]);
    receipt("restore", "active_module_unloaded"_a = false);
  });
  try {
    g["package"]("active"_a = false);
    FAIL("retiring deployment admitted on current hardware");
  } catch (const py::error_already_set& error) {
    if (!error.matches(PyExc_RuntimeError))
      throw;
    REQUIRE(text(error.value()) ==
            (closed ? "changed NVIDIA GPU inventory" : "missing GPU deployment identity"));
  }
  const auto artifact = prefix / "gpu-unlock.lock.json";
  const auto original = read_text_file(artifact);
  put(artifact, "changed");
  auto enroll = [&] {
    g["enroll_upgrade"](source, candidate, "application");
  };
  refuses(enroll, "changed installed artifact", PyExc_RuntimeError);
  REQUIRE(fs::exists(entry));
  put(artifact, original);
  enroll();
  const auto history = records / "history" / previous;
  REQUIRE(text(load_json(history / "closed.json")["nonce"]) == "current-trial");
  REQUIRE(text(load_json(history / "restore.json")["package"]) == previous);
  REQUIRE(entries(records, ".json") == std::set<std::string>{"enrolling", "predecessor"});
  REQUIRE(text(read_receipt("predecessor")["identity"]) == previous);
  REQUIRE(read_text_file(history / entry.filename()) == "owned boot");
  REQUIRE_FALSE(fs::exists(entry));
  enroll();
  for (const auto& path : fs::directory_iterator(records))
    if (path.path().extension() == ".json")
      REQUIRE(text(load_json(path.path())["package"]) == candidate);
}

TEST_CASE("kernel maintenance retains two boot choices and recovers interrupted copies",
          "[dma_package]") {
  isolated([](const fs::path& base) {
    maintain_stock(base);
    for (bool closed : {false, true})
      upgrade_enrollment(base / (closed ? "closed" : "open"), closed);
  });
}

TEST_CASE("the live DMA trial, recovery and receipts match the exact installed build",
          "[dma_package]") {
  const fs::path state("/host/var/lib/mmltk-dma"), installed("/host/usr/local/lib/mmltk-dma");
  if (!fs::is_regular_file("/host/run/mmltk-dma/verified.json"))
    SKIP("Optional installation receipt audit unavailable on this boot");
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
      const auto deb_version = pin.at("driver").at("version").get<std::string>();
      const auto version = deb_version.substr(0, deb_version.find('-'));
      driver["version"] = version;
      driver["source"] =
          "Ubuntu " + pin.at("driver").at("package").get<std::string>() + " " + deb_version;
      CHECK(pin.at("copyright_sha256") == digest(installed / "licenses/NVIDIA"));
      CHECK(manifest.at("release") ==
            lock.at("sources").at("linux-dmabuf").at("release").get<std::string>() + "-nv" +
                version);
      for (const auto* item : {"InRelease", "main.Packages", "restricted.Packages"})
        CHECK(fs::is_regular_file(installed / "provenance/ubuntu" / item));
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
    if (ubuntu)
      CHECK(live.at("devices").at(bdf).at("domain") == "none");
  }
  const auto unlock = read(installed / "gpu-unlock.lock.json");
  const auto bdf = unlock.at("pci").get<std::string>();
  const bool matched = deployment.at("devices").contains(bdf) &&
                       deployment.at("devices").at(bdf).at("device") == unlock.at("device");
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
    CHECK(module.at("note") == io::sha256_hex(io::sha256_bytes(
                                   {bytes.data(), static_cast<std::size_t>(stream.gcount())})));
  }
  auto get = [&](const std::string& action) {
    auto result = read(state / (action + ".json"));
    REQUIRE(result.at("action") == action);
    REQUIRE(result.at("package") == identity);
    REQUIRE(result.at("qualified") == false);
    REQUIRE(result == read(state / "receipts" / result.at("boot").get<std::string>() /
                           (result.at("timestamp").get<std::string>() + "-" + action + ".json")));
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
  if (trial.at("boot") == live.at("boot"))
    CHECK_FALSE(trial.at("reboot_required").get<bool>());
  CHECK(trial.at("stock") == installation.at("stock"));
  if (fs::exists(state / "closed.json"))
    REQUIRE(get("closed").at("nonce") != active.at("nonce"));
  // A persistent default records the recovery entry when activated. Restoring
  // stock is a separate host operation that revokes the live trial.
  const bool persistent = fs::exists(state / "default.json");
  if (ubuntu) {
    REQUIRE(persistent);
    CHECK(installation.at("stock").at("release") == lock.at("ubuntu").at("release"));
    CHECK(installation.at("stock").at("entry") == "0");
    CHECK(installation.at("files").contains("/boot/grub/custom.cfg"));
    CHECK(
        installation.at("files").at("/boot/config-" + manifest.at("release").get<std::string>()) ==
        manifest.at("files").at("config"));
    CHECK(installation.at("files").contains("/boot/mmltk-dma-vmlinuz-" +
                                            manifest.at("release").get<std::string>()));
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

TEST_CASE("userspace DMA repack preserves exact kernel artifacts and rejects changed kernel inputs",
          "[dma_package]") {
  isolated([](const fs::path& cache) {
    auto g = kernel_reuse();
    const object recipe = g["kernel_recipe"];
    const auto previous = cache / token('a'), binary = cache / ("binary-" + token('b'));
    put(cache / "current", previous.filename().string() + "\n");
    const dict lock("sources"_a = dict("nccl-vramshare"_a = dict("version"_a = "new"),
                                       "exporter"_a = dict("abi"_a = 1)),
                    "distributed_sha256"_a = field("kernel.cu", "new"), "input_sha256"_a = dict());
    const dict driver("version"_a = "test", "abi"_a = 1);
    dict inputs("build-package"_a = digest(package() / "build-package"),
                "builder"_a = "new-builder", "development"_a = "new-payload",
                "sources.lock.json"_a = "new-lock", "stock"_a = "same-stock",
                "usb/usb_vram.c"_a = "same-producer", "nccl_source.py"_a = "new-NCCL",
                "Dockerfile.stock-build"_a = "same-kernel-toolchain");
    dict old = inputs.attr("copy")();
    old.attr("update")(
        "build-package"_a = "110112e795ea992540cc201c3e01eb4918b84cfb8ff462375c812d34a5601d88",
        "builder"_a = "original-builder", "development"_a = "old-payload",
        "nccl_source.py"_a = "old-NCCL");
    put(previous / "sources.lock.json", dumps(lock));
    put(previous / "development.json", dumps(load_json("/usr/share/mmltk/nvidia-payload.json")));
    put(binary / "vmlinuz", "exact original kernel");
    put(binary / "nvidia.ko", "exact original signed module");
    auto digests = [&](const fs::path& directory) {
      dict files;
      for (const auto& file : fs::directory_iterator(directory))
        files[str(file.path().filename().string())] = g["digest"](file.path());
      return files;
    };
    dict metadata("release"_a = "retained-release", "driver"_a = driver,
                  "nccl"_a = dict("old"_a = true));
    dict record("inputs"_a = old, "kernel_recipe"_a = recipe, "metadata"_a = metadata,
                "files"_a = digests(binary));
    dict manifest("binary_selection"_a = token('b'), "files"_a = digests(previous));
    auto save = [&] {
      put(binary / "binary.json", dumps(record));
      put(previous / "manifest.json", dumps(manifest));
    };
    save();
    list calls;
    g["build_nccl"] = cpp_function([calls](object, object stage) mutable {
      calls.append(stage);
      return dict("new"_a = true);
    });
    g.attr("update")("CACHE"_a = cache, "DRIVER"_a = driver, "LOCK"_a = lock,
                     "binary_inputs"_a = inputs, "STOCK"_a = py::none(), "REQUEST"_a = py::none());
    auto run = [&](const std::string& name) {
      const auto stage = cache / name;
      REQUIRE(fs::create_directory(stage));
      return g["reuse_kernel"](stage, cache, inputs);
    };
    const dict updated = run("positive");
    REQUIRE(text(updated["release"]) == "retained-release");
    REQUIRE(same(updated["nccl"], dict("new"_a = true)));
    REQUIRE(same(updated["kernel_origin"],
                 dict("selection"_a = token('b'), "builder"_a = "original-builder")));
    REQUIRE(text(updated["boot_identity"]) == digest(previous / "manifest.json"));
    check_files(record["files"], cache / "positive");
    REQUIRE_FALSE(fs::exists(cache / "positive/binary.json"));
    for (const auto* key : {"usb/usb_vram.c", "stock", "Dockerfile.stock-build"}) {
      const object before = inputs[key];
      inputs[key] = "changed";
      REQUIRE(run("refuse-" + changed(key, "/", "-")).is_none());
      inputs[key] = before;
    }
    for (const auto* key : {"platform", "devices", "unlock"}) {
      inputs["hardware"] = field(key, "changed");
      REQUIRE(run(std::string("refuse-") + key).is_none());
    }
    inputs.attr("pop")("hardware");
    record.attr("pop")("kernel_recipe");
    save();
    REQUIRE(run("legacy-recipe-with-different-kernel").is_none());
    old["build-package"] = "unknown-recipe";
    save();
    REQUIRE(run("unknown-recipe").is_none());
    record["kernel_recipe"] = recipe;
    metadata["boot_identity"] = updated["boot_identity"];
    save();
    const dict current = run("current-recipe");
    REQUIRE(same(current["nccl"], dict("new"_a = true)));
    REQUIRE(same(current["boot_identity"], updated["boot_identity"]));
    record["kernel_recipe"] = "changed-recipe";
    save();
    REQUIRE(run("changed-recipe").is_none());
    record["kernel_recipe"] = recipe;
    metadata["driver"] = dict("version"_a = "different", "abi"_a = 1);
    save();
    REQUIRE(run("changed-driver").is_none());
    metadata["driver"] = driver;
    save();
    dict moved = driver.attr("copy")();
    moved["pci"] = items(first);
    g["DRIVER"] = moved;
    auto relocate = [&](const std::string& name) {
      const dict result = run(name);
      REQUIRE(same(result["driver"], moved));
      check_files(record["files"], cache / name);
      return result;
    };
    REQUIRE(same(relocate("relocated-gpu")["boot_identity"], updated["boot_identity"]));
    const dict request("kernel"_a = dict("version"_a = "stock"), "architecture"_a = "x86_64");
    dict files;
    for (const auto* name :
         {"linux.tar.gz", "config", "dma.patch", "nvidia.tar.xz", "NVIDIA-LICENSE"})
      files[name] = std::string(name) + "-verified";
    auto stock_identity = [&](const dict& selected) {
      const dict binding("kernel"_a = request["kernel"], "driver"_a = selected,
                         "architecture"_a = request["architecture"], "sources"_a = files);
      return io::sha256_text_hex(text(g["json"].attr("dumps")(binding, "sort_keys"_a = true)));
    };
    dict prior = driver.attr("copy")();
    prior["pci"] = items(first, second);
    metadata["driver"] = prior;
    old["stock"] = stock_identity(prior);
    inputs["stock"] = stock_identity(moved);
    manifest["stock"] = request.attr("copy")();
    save();
    g.attr("update")("STOCK"_a = cache, "REQUEST"_a = request,
                     "prepared"_a = dict("files"_a = files));
    relocate("relocated-stock-gpu");
    files["linux.tar.gz"] = "changed-linux";
    REQUIRE(run("refuse-changed-stock-source").is_none());
    g.attr("update")("STOCK"_a = py::none(), "REQUEST"_a = py::none(), "DRIVER"_a = driver);
    metadata["driver"] = driver;
    old["stock"] = "same-stock";
    inputs["stock"] = "same-stock";
    save();
    put(binary / "nvidia.ko", "corrupted module");
    refuses([&] { run("corrupted-module"); }, "artifact changed", PyExc_RuntimeError);
    REQUIRE(calls.size() == 4);
  });
}

TEST_CASE("the donor loader resolves its recorded Torch, CUDA, NCCL and TensorRT objects",
          "[dma_package]") {
  const auto payload = read("/usr/share/mmltk/nvidia-payload.json");
  const auto& artifacts = payload.at("artifacts");
  const auto& selected = payload.at("nccl");
  const auto lock = read(checkout() / "platform/gpu-dma/sources.lock.json");
  CHECK(selected.at("sources") == lock.at("distributed_sha256"));
  CHECK(selected.at("patch") ==
        digest(checkout() / "platform/gpu-dma/patches/nccl-distributed.patch"));
  CHECK(selected.at("donor").at("sha256") ==
        lock.at("donor_sha256").at("/usr/lib/x86_64-linux-gnu/libnccl.so.2.32.6"));
  CHECK(selected.at("sha256") != selected.at("donor").at("sha256"));
  const auto probe = selected.at("probe").get<std::string>();
  REQUIRE(probe == "/opt/nvidia/libexec/mmltk-nccl-check");
  REQUIRE(artifacts.at(probe) == digest(probe));
  REQUIRE(selected.at("probe_sha256") == artifacts.at(probe));
  for (const auto* source : {"-1", "0", "1x", "2147483648"}) {
    const auto result =
        mmltk::testsupport::run_subprocess_capture_output({probe, source, "0", "0"});
    CHECK(result.exit_code == 2);
    CHECK(result.output_text.contains("invalid publication coordinates"));
  }
  const auto refused =
      mmltk::testsupport::run_subprocess_capture_output({probe, "10000", "10001", "0"});
  CHECK(refused.exit_code != 0);
  CHECK(refused.output_text.contains("publication CHECK"));
  namespace process = mmltk::frameworks::process;
  try {
    (void)process::run_captured_child_process(
        "CUDA publication CHECK", "validator",
        [&](int output, int errors) {
          process::prepare_captured_output_child(output, errors);
          (void)::kill(::getpid(), SIGSTOP);
          ::execl(probe.c_str(), probe.c_str(), "0", "1", "0", nullptr);
          process::fail_child_setup(errors, process::ChildSetupStage::Exec);
        },
        {}, std::chrono::milliseconds(200));
    FAIL("a stopped publication child lacked a deadline");
  } catch (const process::CapturedChildAborted& failure) {
    CHECK(failure.reason() == process::CapturedChildAbortReason::TimedOut);
  }
  for (const auto* library : {"libtorch.so", "libtorch_cpu.so", "libtorch_cuda.so",
                              "libcudart.so.13", "libnvinfer.so.11", "libnccl.so.2"}) {
    INFO(library);
    const auto close = [](void* handle) {
      ::dlclose(handle);
    };
    std::unique_ptr<void, decltype(close)> handle(::dlopen(library, RTLD_NOW | RTLD_LOCAL), close);
    if (!handle)
      FAIL(::dlerror());
    link_map* mapping{};
    REQUIRE(::dlinfo(handle.get(), RTLD_DI_LINKMAP, &mapping) == 0);
    const auto file = fs::canonical(mapping->l_name);
    REQUIRE(artifacts.at(file.string()) == digest(file));
    if (std::string_view(library) == "libnccl.so.2") {
      REQUIRE(selected.at("path") == file.string());
      CHECK(selected.at("sha256") == digest(file));
      for (const auto* symbol : {"ncclMmltkPublicationCheck", "ncclMmltkPublicationObserve",
                                 "ncclMmltkWriteTail", "ncclMmltkWriteRectangle"})
        CHECK(::dlsym(handle.get(), symbol) != nullptr);
    }
  }
}
}  // namespace
