module;
#include "platform/gpu-dma/usb/usb_vram_uapi.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/common/system/cpu_partition.h"
export module mmltk.tools.container_commands;
import std;
import mmltk.tools.tool_command;
export {
 namespace mmltk::container_commands {
 inline std::string tool(tools::command::Command selected) { return tools::command::shell_invocation(selected, {}, {}, "/workspace/build/tools/mmltk"); }
 using tools::command::Command;
 inline void compiler_devices(std::vector<std::string>& args, bool graphical, bool capture_rt, const std::vector<std::string>& raw_endpoints, bool uvc, bool usb_vram = false, bool ordinary = false) {
  // The device controller enforces major/minor permissions even through
  // alternative names on the host tree. No block or misc-class wildcards.
  args.insert(args.end(),
   {"--security-opt", "no-new-privileges", "--security-opt", "seccomp=unconfined", "--cap-drop", "ALL", "--tmpfs", "/host/dev:ro,nodev,noexec,nosuid", "--env", "MMLTK_COMPILE_HOST_ROOT=/host"});
  if (graphical) {
   for (const auto* rule : {"c 81:* rw", "c 116:* rw", "c 189:* rw", "c 226:* rw"}) args.insert(args.end(), {"--device-cgroup-rule", rule});
   if (capture_rt) {
    // A remote cpuset partition requires CAP_SYS_ADMIN in the supervisor.
    // Its workload drops root credentials before exec with no-new-privileges.
    for (const auto* capability : {"CHOWN", "DAC_OVERRIDE", "FOWNER", "SETUID", "SETGID", "KILL", "SYS_PTRACE", "SYS_ADMIN"}) args.insert(args.end(), {"--cap-add", capability});
    if (!ordinary) args.insert(args.end(), {"--volume", std::string("/proc/irq:") + common::system::capture_irq_mount + ":rw"});
    if (usb_vram && std::filesystem::is_character_file(USB_VRAM_NODE)) args.insert(args.end(), {"--env", "MMLTK_CAPTURE_KERNEL_SESSION=1", "--device", USB_VRAM_NODE ":" USB_VRAM_NODE ":rw"});
    if (uvc) args.insert(args.end(), {"--volume", "/sys/bus/usb/drivers/uvcvideo:/sys/bus/usb/drivers/uvcvideo:rw"});
   }
  }
  for (const auto& endpoint : raw_endpoints) args.insert(args.end(), {"--device", endpoint + ":" + endpoint + ":rw"});
 }
 enum class TestInputs { Ordinary, Raw, Dataset };
 inline TestInputs test_inputs(std::string_view program) {
  if (program == "mmltk_backend_imaging_explore_tests") return TestInputs::Raw;
  if (program == "mmltk_backend_data_tests" || program == "mmltk_acceptance" || program == "mmltk_entrypoints_cli_tests" || program == "mmltk_backend_models_rfdetr_training_tests" ||
      program == "mmltk_backend_models_rfdetr_inference_tests" || program == "mmltk_backend_models_rfdetr_export_tests")
   return TestInputs::Dataset;
  return TestInputs::Ordinary;
 }
 // Use the same mounted build for the suite. The shell owns only sequencing and
 // receipts. Each executable still gets a fresh process and unmodified argv.
 inline std::vector<std::string> native_test_batch(const std::vector<std::string>& names, const std::string& directory, const std::string& report) {
  std::vector<std::string> args{
   "/bin/bash", "-c", R"SH(
set -u
trap 'exit 130' INT
trap 'exit 143' TERM
exec 3>"$1" || exit 125
directory=$2
count=$3
shift 3
programs=("${@:1:count}")
shift "$count"
first=0
for item in "${programs[@]}"; do
    program=${item:1}
    printf 'mmltk: running %s\n' "$program"
    start=$EPOCHREALTIME
    (
        if [[ $item == 0* ]]; then unset MMLTK_DMA_STORAGE_LAYOUT MMLTK_DMA_FILE_UNAVAILABLE; fi
        exec "$directory/$program" "$@" 3>&-
    )
    status=$?
    finish=$EPOCHREALTIME
    printf '%s\t%d\t%s\t%s\n' "$program" "$status" "$start" "$finish" >&3 || exit 125
    printf 'mmltk: %s exited with status %d\n' "$program" "$status"
    if ((first == 0)); then first=$status; fi
done
exit "$first"
)SH",
   "mmltk-native-tests", report, directory, std::to_string(names.size())
  };
  for (const auto& name : names) args.push_back((test_inputs(name) == TestInputs::Dataset ? "1" : "0") + name);
  return args;
 }
 // The packaged acceptance child has two process roles: enumeration enters the
 // executable directly; execution may enter the owned private compositor.
 inline bool workspace_uses_compositor(bool headless, const std::vector<std::string>& arguments) { return headless && (arguments.empty() || arguments.front() != "--list-tests"); }
 inline std::vector<std::string> workspace_test_command(bool headless, const std::string& executable, const std::vector<std::string>& arguments, const std::string& runtime_image,
  const std::string& validation_image, const std::vector<std::string>& prefix = {}) {
  std::vector<std::string> result;
  auto program = prefix;
  program.push_back(executable);
  program.insert(program.end(), arguments.begin(), arguments.end());
  if (workspace_uses_compositor(headless, arguments)) {
   result = {"--ulimit", "core=1:1", "--entrypoint", "/workspace/build/tools/mmltk", validation_image};
   std::vector<std::string> inner{"--"};
   inner.insert(inner.end(), program.begin(), program.end());
   auto command = tools::command::self_invocation(Command::headless_compositor, inner, {}, "/workspace/build/tools/mmltk");
   result.insert(result.end(), command.begin() + 1, command.end());
  } else {
   result = {"--entrypoint", program.front(), prefix.empty() ? runtime_image : validation_image};
   result.insert(result.end(), program.begin() + 1, program.end());
  }
  return result;
 }
 inline const std::string configure_release = R"MMLTK(         )MMLTK" + tool(Command::configure_cmake_graph) + R"MMLTK( \
             release "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release" \
             -DBUILD_MMLTK_BROWSER_HOST=ON \
             -DBUILD_MMLTK_FIREFOX_RUNTIME=ON \
             -DMMLTK_CPU_TARGET="${MMLTK_CPU_TARGET}" \
             -DMMLTK_BUILD_JOBS="${MMLTK_JOBS}" \
             -DMMLTK_FIREFOX_CACHE_ROOT="${MMLTK_FIREFOX_CACHE_ROOT}"
)MMLTK";
 inline const std::string format_iced = tool(Command::run_traced_command) + R"MMLTK( cargo_fmt_iced_aw \
             cargo fmt --manifest-path /workspace/third_party/iced_aw/Cargo.toml
         )MMLTK" + tool(Command::run_traced_command) +
                                        R"MMLTK( cargo_fmt_frontend_iced \
             cargo fmt --manifest-path /workspace/src/frontend/iced/Cargo.toml --package mmltk-browser-app --package mmltk-studio-compiler
)MMLTK";
 inline const std::string release_ninja = R"MMLTK(set -euo pipefail
         capture_compiler_cache_stats() {
             if [[ -n "${MMLTK_CCACHE_STATS_FILE:-}" ]]; then
                 ccache --show-stats >"${MMLTK_CCACHE_STATS_FILE}" 2>&1 || true
             fi
             if [[ -n "${MMLTK_FIREFOX_SCCACHE_STATS_FILE:-}" ]]; then
                 sccache_bin="${MOZBUILD_STATE_PATH}/sccache/sccache"
                 if [[ -x "${sccache_bin}" ]]; then
                     "${sccache_bin}" --show-stats \
                         >"${MMLTK_FIREFOX_SCCACHE_STATS_FILE}" 2>&1 || true
                 fi
             fi
         }
         trap capture_compiler_cache_stats EXIT
         if [[ -n "${MMLTK_CCACHE_STATS_FILE:-}" ]]; then
             ccache --zero-stats
         fi
         sccache_bin="${MOZBUILD_STATE_PATH}/sccache/sccache"
         if [[ -x "${sccache_bin}" && -n "${MMLTK_FIREFOX_SCCACHE_STATS_FILE:-}" ]]; then
             "${sccache_bin}" --zero-stats || true
         fi
         )MMLTK" + format_iced + configure_release +
                                          R"MMLTK(         )MMLTK" + tool(Command::run_traced_command) + R"MMLTK( ninja_build \
             cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release" \
             --parallel "${MMLTK_JOBS}"
         )MMLTK" + tool(Command::check_toolchain_invariants) +
                                          R"MMLTK( \
             --repo-root /workspace --build-dir "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release")MMLTK";
 inline const std::string protocol = R"MMLTK(set -euo pipefail
         cargo fetch --locked \
             --manifest-path /workspace/src/frontend/iced/Cargo.toml \
             --target x86_64-unknown-linux-gnu
)MMLTK" + configure_release + R"MMLTK(         cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release" \
             --parallel "${MMLTK_JOBS}" \
             --target mmltk_protocol_v17_generation
         )MMLTK" + tool(Command::check_toolchain_invariants) +
                                     R"MMLTK( \
             --repo-root /workspace --build-dir "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release")MMLTK";
 inline const std::string bindings = R"MMLTK(set -euo pipefail
         cargo fetch --locked \
             --manifest-path /workspace/src/frontend/iced/Cargo.toml \
             --target x86_64-unknown-linux-gnu
         )MMLTK" + tool(Command::configure_cmake_graph) +
                                     R"MMLTK( \
             release "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/application-bindings-release" \
             -DBUILD_MMLTK_BROWSER_HOST=OFF \
             -DBUILD_MMLTK_FIREFOX_RUNTIME=OFF \
             -DMMLTK_BUILD_JOBS="${MMLTK_JOBS}" \
             -DMMLTK_FIREFOX_CACHE_ROOT="${MMLTK_FIREFOX_CACHE_ROOT}"
         cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/application-bindings-release" \
             --parallel "${MMLTK_JOBS}" \
             --target mmltk_protocol_v17_generation
         )MMLTK" + tool(Command::check_toolchain_invariants) +
                                     R"MMLTK( \
             --repo-root /workspace --build-dir "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/application-bindings-release")MMLTK";
 inline const std::string shiftlut = R"MMLTK(set -euo pipefail
         build="${MMLTK_CONTAINER_CACHE_ROOT}/cmake/shiftlut-export"
         if [[ "${MMLTK_SHIFTLUT_MODE}" == "--export-only" ]]; then
             )MMLTK" + tool(Command::configure_cmake_graph) +
                                     R"MMLTK( release "${build}" \
                 -DBUILD_MMLTK_BROWSER_HOST=OFF -DBUILD_MMLTK_FIREFOX_RUNTIME=OFF \
                 -DMMLTK_BUILD_JOBS="${MMLTK_JOBS}"
             cmake --build "${build}" --parallel "${MMLTK_JOBS}" \
                 --target mmltk_shiftlut_model_generator
         fi
         if [[ "${MMLTK_SHIFTLUT_MODE}" == "--verify-only" ]]; then
             build="${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release"
         fi
         python3 /workspace/src/backend/imaging/upscale/export_shiftlut_lut_onnx.py \
             --source /shiftlut-source \
             --generator "${build}/mmltk_shiftlut_model_generator" \
             --output /workspace/src/backend/imaging/upscale/assets/ShiftLUT_fp32.onnx \
             --validation /workspace/build/validation/atlas-viewer-residency/shiftlut \
             "${MMLTK_SHIFTLUT_MODE}")MMLTK";
 inline const std::string firefox_format = R"MMLTK(set -euo pipefail
         )MMLTK" + tool(Command::run_traced_command) +
                                           R"MMLTK( rustfmt_firefox_wgpu \
             rustfmt --edition 2021 \
             /workspace/third_party/firefox/gfx/wgpu_bindings/src/server.rs \
             /workspace/third_party/firefox/gfx/wgpu_bindings/src/mmltk_workspace_channel.rs)MMLTK";
 inline const std::string gui_build = R"MMLTK(set -euo pipefail
         cargo fetch --locked \
             --manifest-path /workspace/src/frontend/iced/Cargo.toml \
             --target wasm32-unknown-unknown
         )MMLTK" + tool(Command::configure_cmake_graph) +
                                      R"MMLTK( \
             gui "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui"
         )MMLTK" + format_iced + R"MMLTK(         cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui" \
             --parallel "${MMLTK_JOBS}" --target mmltk_frontend_iced_check
         cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui" \
             --parallel "${MMLTK_JOBS}" --target mmltk_frontend_iced_bundle
         )MMLTK" + tool(Command::check_toolchain_invariants) +
                                      R"MMLTK( \
             --repo-root /workspace --build-dir "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui")MMLTK";
 inline const std::string package = R"MMLTK(set -euo pipefail
         next_stage="${MMLTK_CONTAINER_RELEASE_STAGE_ROOT}.next"
         rm -rf -- "${next_stage}"
         cmake --install "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/release" \
             --prefix "${next_stage}"
         printf "%s\n" "${MMLTK_PACKAGE_FINGERPRINT}" >"${next_stage}/.mmltk-package-fingerprint")MMLTK";
 inline const std::string shutdown = R"MMLTK(milliseconds_duration() { printf '%s.%03ds' "$(( $1 / 1000 ))" "$(( $1 % 1000 ))"; }

        signal_name="$1"
        grace_ticks="$2"
        runtime_pid="$(pgrep -o -f "[/]opt/mmltk/bin/mmltk-browser-host" 2>/dev/null || true)"
        if [ -z "${runtime_pid}" ]; then
            exit 0
        fi

        signal_runtime() {
            signal_name="$1"
            kill "-${signal_name}" "${runtime_pid}" 2>/dev/null || true
        }

        wait_runtime() {
            wait_ticks="$1"
            wait_milliseconds=$((wait_ticks * 100))
            if ! pgrep -f "[/]opt/mmltk/bin/mmltk-browser-host" >/dev/null 2>&1; then
                return 0
            fi
            if timeout --foreground --signal=KILL "$(milliseconds_duration "${wait_milliseconds}")" \
                    pidwait -o -f "[/]opt/mmltk/bin/mmltk-browser-host"; then
                return 0
            fi
            ! pgrep -f "[/]opt/mmltk/bin/mmltk-browser-host" >/dev/null 2>&1
        }

        signal_runtime "${signal_name}"
        if wait_runtime "${grace_ticks}"; then
            exit 0
        fi
        signal_runtime TERM
        if wait_runtime 10; then
            exit 0
        fi
        signal_runtime KILL
        wait_runtime 10 || true
        exit 1
    )MMLTK";
 inline const std::string gpu_compile = R"MMLTK(
            gpu_flags=()
            if [[ "${MMLTK_DIAGNOSTIC_GPU}" == 1 ]]; then
                gpu_flags=(-L"${CUDA_HOME}/lib64/stubs" -lcuda -lvulkan)
            fi
            onnx_flags=()
            if [[ "${MMLTK_DIAGNOSTIC_ONNX}" == 1 ]]; then
                mkdir -p /tmp/mmltk-system-protobuf && ln -s /usr/include/google /tmp/mmltk-system-protobuf/google || exit
                onnx_flags=(-DONNX_ML=1 -DONNX_NAMESPACE=mmltk_onnx -I/tmp/mmltk-system-protobuf -I/opt/onnx/include
                    -fuse-ld=mold /opt/onnx/lib/libonnx.a /opt/onnx/lib/libonnx_proto.a -lprotobuf -pthread)
            fi
            torch_flags=()
            if [[ "${MMLTK_DIAGNOSTIC_TORCH}" == 1 ]]; then
                torch_root=$(python3 -c "import torch; print(torch.__path__[0])") || exit
                torch_abi=$(python3 -c "import torch; print(int(torch._C._GLIBCXX_USE_CXX11_ABI))") || exit
                torch_flags=(-isystem "${torch_root}/include" -isystem "${torch_root}/include/torch/csrc/api/include"
                    -D_GLIBCXX_USE_CXX11_ABI="${torch_abi}" -L"${torch_root}/lib"
                    -L"${CUDA_HOME}/lib64" -ltorch -ltorch_cpu -ltorch_cuda -lc10 -lc10_cuda -lcudart)
            fi
            exec /opt/gcc-16.2/bin/g++ -std=c++26 -freflection -O2 -g -Wall -Wextra \
                -Wno-missing-field-initializers \
                -I/diagnostic/include -I"${CUDA_HOME}/include" "/diagnostic/source/${MMLTK_DIAGNOSTIC_SOURCE}" \
                "${gpu_flags[@]}" \
                "${onnx_flags[@]}" "${torch_flags[@]}" \
                -o /diagnostic/output/probe
        )MMLTK";
 inline const std::string contract = R"MMLTK(
        test -x /opt/mmltk/bin/mmltk-browser-host &&
        test -x /opt/mmltk/bin/mmltk-browser-bundle-contract &&
        test -x /opt/mmltk/lib/mmltk/firefox/firefox &&
        test -r "$1/index.html" &&
        test -s "$1/browser_protocol.marker"
    )MMLTK";
 inline const std::string firefox_lock = R"MMLTK(set -euo pipefail
             cd /workspace/third_party/firefox
             cargo --config .cargo/config.toml.in metadata \
                 --manifest-path Cargo.toml --offline \
                 --format-version 1 >/dev/null)MMLTK";
 inline const std::string gui_lock = R"MMLTK(set -euo pipefail
             cargo fetch \
                 --manifest-path /workspace/src/frontend/iced/Cargo.toml \
                 --target x86_64-unknown-linux-gnu)MMLTK";
 inline const std::string test_help = R"MMLTK(Test suites
  application-systems  Independent application system suites
  application-contracts  Isolated application domain and service contract suite
  transport  Isolated browser physical transport and attachment suite
  browser-runtime  Isolated Firefox process-owner and shell shutdown suite
  workspace-wayland  Opt-in packaged Wayland/NVIDIA browser hardware suite
  cuda-vulkan     Standalone CUDA/Vulkan FD, timeline, pixel and process-exit diagnostic (no browser)
  headless-compositor  Verify the NVIDIA headless Wayland compositor and protocols
  headless-compositor-tool  Headless session ownership and failure-handling fixture suite
  browser-app  Iced client protocol, state, and transport unit suite
  cleanup-tool  Cleanup, declaration classification, and formatter fixture suite
  log-query-tool  Runtime log parser, query, correlation, and output fixture suite
  core    Core dataset/runtime/compiler Catch2 suite
  gui     Unavailable in the native Catch2 suite
  tsan    Unavailable in the native Catch2 suite
  rfdetr  RF-DETR native/model Catch2 suite
  rfdetr-profile  Training profile (dev); --executable mmltk_rfdetr_profile_runner for inference (release)
  data-profile    Opt-in CPU compile/resample and CUDA loader profile runner
  build   Build every available native release test target without running tests
  all     Build native targets; run ordinary native, browser-app, cleanup-tool, log-query, and compositor suites

Use: ./mmltk --test <suite> [test options] [-- <Catch2 args...>]
For browser-app, arguments after -- are Cargo test arguments.
  Prefix --js-test-name-pattern <pattern> to select JavaScript cases, or
  --rust-package <package> to run one Rust package without JavaScript.
For cleanup-tool, use -- --test-name-pattern PATTERN to rerun selected native cases.
For log-query-tool, arguments after -- select Class.test_method cases.
Use ./mmltk --test log-query-tool --tools-ownership for the focused cold tools
ownership fixture with root UID/GID handoff capabilities; normal cases keep
their restricted container permissions.
For headless-compositor, arguments after -- run a command in the private compositor.
For cuda-vulkan, arguments after -- are width height allocation-pairs transfers validation context-mode memory-owner process-mode; use -- --help.
Test options:
  --with-upstream             Opt in to RF-DETR upstream references and historical-session preparation (may exceed 1 TiB)
  --with-upstream=quantization  Prepare deployment precision references on the separately pinned exporter
  --with-upstream=encoder-pretraining  Prepare only base encoder initialization evidence; no detector inventory or historical session
  --executable <target>       Build and run one executable owned by the suite
  --config <release|dev>      Select the containerized CMake graph
  --env <NAME[=VALUE]>        Forward an additional environment variable
  --headless-compositor      Run workspace-wayland in a private NVIDIA GL Weston session
  --capture-usb=ROUTE        Supervise )MMLTK" +
                                      [] {
  using backend::media::capture::CaptureTransport;
  std::string routes;
  for (const auto entry : frameworks::reflection::enum_entries<CaptureTransport>()) {
   if (entry.value == CaptureTransport::V4l2 || entry.value == CaptureTransport::Auto) continue;
   if (!routes.empty()) routes += ", ";
   routes += entry.name;
  }
  return routes;
 }() + R"MMLTK(. Comparisons use isolated V4L2 as baseline.
  --capture-rt[=NUMA_NODE]   Supervise isolated active camera readiness
  --qualify-capture          Attempt one explicitly selected VRAM transport without granting persistent admission
  Packaged strict desktop pixels use --test workspace-wayland --headless-compositor [typed_desktop] --capture-desktop=DesktopVramDma --qualify-capture
  Benchmarks are opt-in. Use --test core --executable mmltk_backend_data_tests -- [dma_throughput]
  or --test workspace-wayland --headless-compositor -- workspace_wayland_performance for the full sweeps.
  Loaded PCIe path and one-way publication measurements use --test rfdetr --executable mmltk_backend_models_rfdetr_training_tests -- [dma_p2p]
  Native USB qualification uses --test application-systems --executable mmltk_backend_media_live_tests
    --env MMLTK_LIVE_CAMERA_PATH=/dev/videoN [usb_vram_physical] --capture-usb=UsbVramDma --qualify-capture
  Native warmed acquisition uses the same executable and camera with [usb_acquisition] --capture-usb=ROUTE
    and --qualify-capture for UsbVramDma; reports three five-second windows without inference or presentation.
  --compare-rfdetr-selection=1|3  Compare stable and bounded selection on one or three crops with --compare-runtime ID (same image allowed)
  --compare-runtime ID       Five interleaved packaged performance pairs with the local sha256 baseline (requires headless)
  --resume-comparison DIR    Retain qualified pairs and immutable images from DIR; repeat the original treatment options and model path
Packaged studio parity requires --test workspace-wayland --headless-compositor.
Use ./mmltk --runtime-id to identify the local image, then select it with MMLTK_IMAGE.
  --studio-reference DIR     Capture and seal a new reference below build/validation
  --studio-smoke             Capture just the seven uninstrumented tabs with --studio-reference
  --studio-compare DIR       Compare against a sealed reference and write a separate sibling result
  --studio-case NAME         Retry one exact manifest case with --studio-compare (repeatable)
Choose one studio mode. Smoke and focused results never certify the full matrix.
Studio parity owns its launch environment and rejects --env, --compare-runtime, camera options and Catch2 filters.
  --gdb                       Run the selected executable through containerized GDB
  --gdb-command <command>     Add an ordered GDB command (repeatable)
Ordinary all/rfdetr runs never generate upstream references or historical sessions.
Their external-evidence cases skip unless --with-upstream or an explicit --env evidence path is supplied.
)MMLTK";
 inline const std::string oracle_help = R"MMLTK(Usage: ./mmltk --diagnose-rfdetr-upstream [--upstream PATH] [--plus-upstream PATH] [--output PATH] [--inventory-only] [--sdpa default|math]
       ./mmltk --diagnose-rfdetr-upstream --quantization-only [--upstream DEPLOYMENT_CHECKOUT] [--output PATH]
       ./mmltk --diagnose-rfdetr-upstream --encoder-pretraining-only [--output PATH]
       ./mmltk --diagnose-rfdetr-upstream --case ID [--output PATH] [--sdpa default|math]
       ./mmltk --diagnose-rfdetr-upstream --build-only
--build-only builds the isolated native oracle image without weights, upstream checkout, or numerical execution.
--encoder-pretraining-only verifies the three canonical base encoder assets and produces FP32 initialization references only.
It excludes --inventory-only, --case, --backward-operators and --export-reference; it never acquires detector weights or prepares historical sessions.
Compare explicitly with --env MMLTK_RFDETR_ENCODER_PRETRAINING_DIR=PATH and [encoder_pretraining_oracle].
Quantization uses the deployment and Plus pins, the private deployment overlay and COCO validation images.
Compare with --env MMLTK_RFDETR_QUANTIZATION_DIR=PATH.
Other modes require clean core and Plus source pins from tools/oracle/rfdetr_sources.json.
Omitted source paths use managed pinned checkouts; omitted output uses the capability-addressed evidence cache.
--inventory-only verifies/downloads the catalog's official assets through the pinned upstream registries,
then records topology, class evidence, active joint masks and tensor metadata. No product build,
forward, training or numerical comparisons run. Only the managed weights cache and evidence are writable.
Numerical execution requires CUDA FP32/FP16 and includes BF16 when the current device supports it.
Builds a validation-only cached image from the pinned full NGC donor.
Generates full-stock FP32 and controlled FP32/FP16/supported-BF16 evidence for the complete pinned catalog,
then runs core, training, inference and export [upstream_oracle] cases against that shared reference.
--sdpa math selects ATen math attention on both sides; default retains accelerated backend selection.
Gates matched-state forward/objectives, complete derivative vectors and identical-gradient AdamW.
Reports per-tensor and independent-trajectory differences separately; success does not certify accuracy or identical training trajectories.
Exit zero requires both stages. References, comparison JSONL and wrapper.log survive comparison failures.
Completed matching evidence is reused; incompatible provenance is rejected. Each comparison attempt has distinct receipts.
This is opt-in validation; ordinary test runs do not generate these archives. Full references can exceed 1 TiB.
--case ID prepares exactly one named case and stops before native comparisons; selected references never certify the full matrix.
--backward-operators adds bounded intermediate gradient diagnostics to --case; it is disabled by default.
--export-reference includes CPU/CUDA controls and an actual upstream ONNX export for one controlled FP32 batch-one --case; it is disabled by default.
Retry comparisons with --test ... --env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=PATH.
MMLTK_RFDETR_ORACLE_TRACE=1 enables opt-in JSONL producer stages.
The source mounts are read-only. Producer timeout: 48 hours (172800 seconds); signals use bounded wrapper cancellation.
)MMLTK";
 inline constexpr std::string_view gpu_dma_help = R"MMLTK(Usage: ./mmltk --gpu-dma status|preflight|build|check|install|activate|verify|restore|qualify
       ./mmltk --gpu-dma enroll MANIFEST_SHA256 [BROWSER_HOST_SHA256]
       ./mmltk --gpu-dma peer-path SOURCE_BDF DESTINATION_BDF
       ./mmltk --gpu-dma capture-prerequisite
       ./mmltk --gpu-dma storage
       ./mmltk --gpu-dma admit-raw-target PARTUUID
Storage checks the configured filesystems without writing.
For file shards use absolute host directories or their /host equivalents.
For raw shards select only a user-owned enrolled /dev/mmltk-nvme-<PARTUUID>.
Reopen the GUI after enrollment to refresh its scoped device set. Dedicated partition admission
requires separate root authority, a live verified producer and its exact private allowlist.
Preflight checks the pinned files without changing host settings. Build prepares a private package.
Enroll requires root and the reviewed package digest. For production capture include the reviewed
staged bin/mmltk-browser-host digest at enrollment. Install stages a separate boot entry.
Activate selects the DMA entry as the persistent default and leaves stock available in GRUB. No command reboots or unloads DRM.
Restore selects the stock default and revokes admission.
Retry interrupted enrollment or installation with the same digest and verified stock boot.
Verify and qualify run the GPU memory tests directly. Neither changes boot settings or authorizes a device.
)MMLTK";
 inline const std::string gpu_environment_help = R"MMLTK(Usage: ./mmltk --diagnose-gpu-environment [runtime|wayland-validation|development]
Default: runtime (MMLTK_IMAGE). Other selections reuse existing wrapper images.
Print bounded JSON for the container, kernel, NVIDIA driver/GPU identities,
CUDA/Vulkan libraries and ICD manifests, and explicit virtualization evidence.
Read-only, no network, no image builds/pulls, no application or GPU workload.
)MMLTK";
 inline const std::string process_help =
  R"MMLTK(Usage: ./mmltk --diagnose-processes [WRAPPER_MODE] [--backtrace EXECUTABLE | --terminate EXECUTABLE | --read-file EXECUTABLE --file CONTAINER_PATH] [--pid CONTAINER_PID]
Read-only process snapshots for running wrapper containers owned by this repository.
Shows process names, elapsed/CPU time, CPU/memory use, state and wait channel; omits arguments and environment.
Default snapshots do not alter containers; each daemon query has a 15-second deadline.
--backtrace briefly attaches GDB to one exact native executable, prints thread stacks, and detaches.
--gdb-command COMMAND adds an ordered GDB command before the stacks; repeatable, with the same 35-second attach limit.
--read-file prints an escaped, bounded retained artifact from that process container; maximum 4 MiB.
--pid selects one container PID when the exact executable has several workers.
--comm NAME additionally matches the Linux process name (at most 15 bytes); Firefox is also an accepted executable.
--terminate sends SIGTERM to that exact executable so a stuck test can fail and the suite can continue.
)MMLTK";
 inline const std::string symbols_help = R"MMLTK(Usage: ./mmltk --diagnose-native-symbols [--match REGEX] [--limit N] [--address HEX ...] ARTIFACT...
Inspect repository-relative or installed /opt dependency .a/.o files with the existing development image GCC nm.
Repeat --address HEX with one ELF artifact to resolve crash addresses using addr2line.
--elf-layout reports ELF load segments and build identity for runtime-address translation.
Read-only JSONL, no builds, pulls, network, or GPU execution; 120-second deadline.
)MMLTK";
 inline const std::string link_help = R"MMLTK(Usage: ./mmltk --diagnose-native-link [--graph release|analysis] [--no-save-temps] [--linker-directory DIR] [--trace-symbol SYMBOL] TARGET
Repeat one cached native link with saved LTO intermediates and a linker map (default: release).
Uses the existing development image; repository remains read-only.
Artifacts go under build/diagnostics; no image builds, pulls, or network; 120-second deadline.
)MMLTK";
 inline const std::string gpu_program_help = R"MMLTK(Usage: ./mmltk --diagnose-gpu-program [--no-gpu] [--torch] [--onnx] [--input PATH]... SOURCE.cpp [PROGRAM_ARGS...]
Build one standalone C++26 CUDA-driver/Vulkan diagnostic in the existing development image.
--no-gpu omits NVIDIA injection and graphics linking for CPU-only diagnostics; incompatible with --torch.
--torch adds the pinned PyTorch headers, ABI setting, and native libraries.
--onnx adds the pinned native ONNX and system protobuf headers and libraries.
Each --input mounts one regular file read-only at /diagnostic/input/0, /diagnostic/input/1, and so on.
Pass these paths as PROGRAM_ARGS where the diagnostic expects them.
Run it in the existing Wayland validation image, without starting the application or compositor.
Artifacts go under build/diagnostics; no image builds, pulls, or network.
Compilation and execution each have a 120-second deadline.
)MMLTK";
 }  // namespace mmltk::container_commands
}
