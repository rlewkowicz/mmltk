module;
#include "src/acceptance/tests/wayland/performance_workload.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/common/system/capture_worker_role.h"
#include <nlohmann/json.hpp>
export module mmltk.tools.capture_comparison;
import std;
import mmltk.tools.cpp_support;

namespace mmltk::tools::capture_rt {
namespace {
void observed(bool ok,const std::string& why){if(!ok) throw ToolError(why,2);}
void matching(bool ok,const std::string& why){if(!ok) throw ToolError(why,3);}
void normalize(const json& changes,const json& before,json& applied) {
 if(changes.is_null()) return;
 observed(changes.is_object(),"capture control provenance unavailable");
 for(const auto& [name,transition]:changes.items()) {
  observed(before.contains(name) && applied.contains(name) && before.at(name).is_string() && applied.at(name).is_string(),
           "missing capture control observation: "+name);
  matching(before.at(name)==transition.at("before") && applied.at(name)==transition.at("applied") &&
           transition.at("before")!=transition.at("applied"),"capture control transition mismatch: "+name);
  applied.at(name)=before.at(name);
 }
}
std::string gpu_pci_key(const json& host) {
 observed(host.contains("gpu_pci") && host.at("gpu_pci").is_string(),"selected GPU PCI identity unavailable");
 auto pci=host.at("gpu_pci").get<std::string>();
 if(pci.size()==12) pci="0000"+pci;
 return pci;
}
json gpu_policies(const json& measurement) {
 observed(measurement.contains("rows") && measurement.at("rows").is_string(),"configured GPU controls unavailable");
 std::map<std::string,json> result;
 for(const auto& row:lines(measurement.at("rows").get<std::string>())) {
  if(trim(row).empty()) continue;
  auto fields=split(row,',');
  observed(fields.size()==4,"invalid configured GPU observation");
  for(auto& field:fields) field=trim(field);
  auto pci=fields[0];
  std::ranges::transform(pci,pci.begin(),[](unsigned char ch){return static_cast<char>(std::tolower(ch));});
  observed(!pci.empty() && !result.contains(pci) && !fields[1].empty() && !fields[2].empty() && !fields[3].empty(),"incomplete configured GPU observation");
  result[pci]={{"persistence",fields[1]},{"application_clocks",fields[2]+","+fields[3]}};
 }
 observed(!result.empty(),"configured GPU rows unavailable");
 return result;
}
}
export void compare_capture_policies(const json& host,const json& original,json& candidate,const json& baseline_gpu,const json& candidate_gpu) {
 observed(original.contains("capture_controls") && candidate.contains("capture_controls"),"camera control inventory unavailable");
 const auto& before=original.at("capture_controls");
 auto& after=candidate.at("capture_controls");
 for(auto group:{"host_controls","device_controls"})
  if(host.contains(group)) normalize(host.at(group),before,after);
 for(auto& [key,cpu]:candidate.at("cpus").items()) {
  if(!cpu.contains("governor_control")) continue;
  const auto control=cpu.at("governor_control").get<std::string>();
  if(host.contains("host_controls") && host.at("host_controls").contains(control)) {
   const auto& transition=host.at("host_controls").at(control);
   matching(original.at("cpus").at(key).at("governor")==transition.at("before") &&
            cpu.at("governor")==transition.at("applied"),"governor provenance differs on "+key);
   cpu.at("governor")=transition.at("before");
  }
 }
 matching(before==after,"an independent CPU, IRQ or USB control differs");
 auto baseline=gpu_policies(baseline_gpu),applied=gpu_policies(candidate_gpu);
 const auto pci=gpu_pci_key(host);
 observed(baseline.contains(pci) && applied.contains(pci),"selected GPU configured controls unavailable");
 if(host.contains("gpu_controls")) normalize(host.at("gpu_controls"),baseline.at(pci),applied.at(pci));
 matching(baseline==applied,"independent configured GPU policy differs");
}
namespace {
using backend::media::capture::CaptureTransport;
using common::system::capture_worker_roles;
bool nonempty_string(const json& value) { return value.is_string() && !value.get_ref<const std::string&>().empty(); }
bool positive_integer(const json& value) { return value.is_number_integer() && value > 0; }

void same_configuration(const json& expected,const json& actual,const std::string& reason) {
 if(expected==actual) return;
 // JSON object member order is independent of the physical configuration.
 const auto difference=nlohmann::json::diff(expected,actual);
 if(!difference.empty()) throw ToolError(reason+" at "+difference.front().at("path").get<std::string>(),3);
}

void require_camera(const json& camera, CaptureTransport route) {
 for (auto key : {"path","usb_path","transport"})
  observed(nonempty_string(camera.at(key)),std::string("camera observation unavailable: ")+key);
 const auto& identity=camera.at("identity");
 for (auto key : {"idVendor","idProduct","busnum","devnum","bcdDevice"})
  observed(nonempty_string(identity.at(key)),std::string("camera identity unavailable: ")+key);
 const auto& drivers=camera.at("video_drivers");
 observed(drivers.is_object() && !drivers.empty() && std::ranges::all_of(drivers,nonempty_string),"video interface binding unavailable");
 observed(camera.at("usb_mbps").is_number() && camera.at("usb_mbps")>0,"negotiated USB link speed unavailable");
 for (auto key : {"format","width","height","stride"})
  observed(positive_integer(camera.at(key)),std::string("camera layout unavailable: ")+key);
 for (auto key : {"colorspace","quantization","ycbcr_enc","xfer_func"})
  observed(camera.at(key).is_number_integer(),std::string("camera color observation unavailable: ")+key);
 const auto& rate=camera.at("rate");
 observed(rate.is_array() && rate.size()==2 && std::ranges::all_of(rate,positive_integer),"negotiated rational cadence unavailable");
 matching(camera.at("transport")==frameworks::reflection::enum_name(route),"observed transport differs from requested route");
 if (route!=CaptureTransport::V4l2) {
  for (auto key : {"request_bytes","request_depth"})
   observed(positive_integer(camera.at(key)),std::string("USB request geometry unavailable: ")+key);
  for (auto key : {"persistent_dma","cuda_registered"})
   observed(camera.at(key).is_boolean(),std::string("USB request backing unavailable: ")+key);
 }
}

void require_live_policy(const json& policy,const json& host) {
 const auto& outputs=policy.at("wayland_current_outputs");
 observed(outputs.is_array() && !outputs.empty() && std::ranges::all_of(outputs,[](const json& output) {
  return nonempty_string(output.at("current_mode"));
 }),"current Wayland output mode unavailable");
 const auto& rows=policy.at("gpu").at("rows");
 observed(rows.is_string() && !trim(rows.get_ref<const std::string&>()).empty(),"GPU power/driver conditions unavailable");

 // A setting already at its admitted value produces no transition journal entry.
 // Read the actual selected device from the same canonical inventory as changed controls.
 const auto& power=policy.at("usb_power_control");
 observed(nonempty_string(power),"selected USB power control identity unavailable");
 const fs::path path=power.get<std::string>();
 const auto& port=policy.at("camera").at("usb_path");
 observed(nonempty_string(port),"selected camera USB port unavailable");
 matching(path.is_absolute() && path.filename()=="control" && path.parent_path().filename()=="power" &&
          path.parent_path().parent_path().filename().string()==port,
          "observed USB power control belongs to a different camera");
 const auto check=[&](const char* setting,const json& live) {
  const auto& admitted=host.at(setting);
  observed(nonempty_string(admitted) && nonempty_string(live),std::string("required host policy observation unavailable: ")+setting);
  matching(admitted==live,std::string("live host policy differs from admission: ")+setting);
 };
 check("rt_runtime_us",policy.at("rt_runtime_us"));
 check("rt_period_us",policy.at("rt_period_us"));
 check("usb_power",policy.at("capture_controls").at(power.get_ref<const std::string&>()));
}

// The fixture has independently inspected the live tasks and their effective IRQ route.
// Index workers by physical role; registration order and process identities belong to one run.
json usb_placement(const json& platform,CaptureTransport route,json& ids) {
 const auto& policy=platform.at("clock_policy");
 const auto& camera=policy.at("camera");
 const auto& scheduling=platform.at("capture_scheduling");
 const auto& host=scheduling.at("host");
 require_camera(camera,route);
 const auto& assigned=scheduling.at("worker_cpus");
 const auto& reserved=scheduling.at("reserved");
 const auto& node=scheduling.at("node");
 observed(scheduling.at("mode")=="isolated-active" && node.is_number_integer() && assigned.is_array() &&
          assigned.size()==capture_worker_roles.size() && reserved.is_array() && !reserved.empty(),
          "isolated physical CPU reservation unavailable");
 for (const auto& cpu : reserved) {
  observed(cpu.is_number_integer() && cpu>=0,"reserved CPU identity unavailable");
  const auto& topology=policy.at("cpus").at("cpu"+std::to_string(cpu.get<unsigned>()));
  for(auto key:{"core","package","siblings"})
   observed(nonempty_string(topology.at(key)),std::string("reserved CPU topology unavailable: ")+key);
 }
 const bool direct=route!=CaptureTransport::V4l2;
 const auto expected_roles=direct?capture_worker_roles.size():1U;
 const auto& active=scheduling.at("active_workers");
 observed(active.is_array() && active.size()==expected_roles,"required isolated capture workers unavailable");
 json workers=json::array();
 for (const auto& worker : active) {
  const auto role=worker.at("role").get<unsigned>();
  observed(role<expected_roles && (workers.size()<=role || workers.at(role).is_null()),"invalid or repeated capture worker role");
  for (auto key : {"pid","tid","cpu","numa_node","scheduler","priority"})
   observed(worker.at(key).is_number_integer(),std::string("capture worker observation unavailable: ")+key);
  matching(assigned.at(role)==worker.at("cpu") && worker.at("numa_node")==node &&
           std::ranges::contains(reserved,worker.at("cpu")),"capture worker placement differs from its reservation");
  workers[role]={{"role",role},{"cpu",worker.at("cpu")},{"numa_node",node},{"scheduler",worker.at("scheduler")},{"priority",worker.at("priority")}};
  ids[role]={worker.at("pid"),worker.at("tid")};
 }
 observed(scheduling.at("verified")==true && (!direct || scheduling.at("all_four_active")==true),"verified isolated capture roles unavailable");

 const auto& controller=scheduling.at("controller_observed");
 const auto& irqs=controller.at("irqs");
 observed(nonempty_string(controller.at("pci")) && nonempty_string(controller.at("usb")) &&
          irqs.is_array() && !irqs.empty(),"observed capture controller unavailable");
 matching(controller.at("pci")==host.at("controller") && controller.at("usb")==camera.at("usb_path") &&
          controller.at("usb")==host.at("usb_device"),"capture controller differs from the admitted camera");
 const auto& effective=scheduling.at("xhci_interrupts");
 const auto& admitted=host.at("xhci_irqs");
 observed(admitted.is_object() && !admitted.empty() && effective.is_object(),"observed IRQ routes unavailable");
 json routes=json::object();
 for (const auto& irq : irqs) {
  const auto key=irq.get<std::string>();
  const auto& cpus=effective.at(key).at("effective_cpus");
  observed(nonempty_string(cpus) && nonempty_string(admitted.at(key)),"effective xHCI IRQ CPU route unavailable");
  matching(cpus==admitted.at(key),"effective xHCI IRQ placement changed");
  routes[key]=cpus;
 }
 matching(routes.size()==admitted.size() && routes.size()==effective.size() && scheduling.at("irq_route_verified").get<bool>(),
          "effective xHCI IRQ placement differs from admission");
 const auto& controls=policy.at("capture_controls");
 observed(controls.is_object() && !controls.empty(),"applied host controls unavailable");
 for (auto group:{"host_controls","device_controls"}) {
  if(!host.contains(group) || host.at(group).is_null()) continue;
  for (const auto& [path,transition]:host.at(group).items()) {
   observed(nonempty_string(controls.at(path)) && nonempty_string(transition.at("applied")),"applied host control unavailable: "+path);
   matching(transition.at("applied")==controls.at(path),"applied host control changed: "+path);
  }
 }
 auto gpu=gpu_policies(platform.at("gpu_configured_clocks"));
 const auto pci=gpu_pci_key(host);
 observed(gpu.contains(pci),"selected GPU configured controls unavailable");
 for(auto [setting,field]:{std::pair{"gpu_persistence","persistence"},std::pair{"gpu_application_clocks_mhz","application_clocks"}}) {
  const auto& value=host.at(setting);
  // A null supervisor setting means this control was not applied. The independent
  // configured readback still records the device's value or unsupported status.
  if(!value.is_null()) {
   observed(nonempty_string(value),std::string("configured GPU policy unavailable: ")+setting);
   matching(gpu.at(pci).at(field)==value,std::string("configured GPU policy changed: ")+setting);
  }
 }
 // Previous control values, restoration journals and capability diagnostics
 // remain in the raw supervisor report. The clock policy records live controls.
 json applied={{"rt_runtime_us",host.at("rt_runtime_us")},{"rt_period_us",host.at("rt_period_us")},{"usb_power",host.at("usb_power")},
               {"gpu_pci",pci},{"gpu_persistence",host.at("gpu_persistence")},{"gpu_application_clocks_mhz",host.at("gpu_application_clocks_mhz")}};
 if(direct) for(auto key:{"usb_control_interface","usb_stream_interface"}) {
  observed(host.at(key).is_number_integer(),std::string("admitted USB interface unavailable: ")+key);
  applied[key]=host.at(key);
 }
 return {{"node",node},{"reserved",reserved},{"worker_cpus",assigned},{"workers",std::move(workers)},{"controller",controller},
         {"effective_irq_cpus",std::move(routes)},{"applied_host",std::move(applied)},{"configured_gpu",std::move(gpu)}};
}
}

namespace {
void require_screen_mode(const json& mode) {
 observed(mode.is_object(),"active private monitor configuration unavailable");
 for (auto key : {"geometry","rate"}) {
  const auto& pair = mode.at(key);
  observed(pair.is_array() && pair.size()==2 && std::ranges::all_of(pair,positive_integer),
           std::string("private monitor observation unavailable: ")+key);
 }
 observed(positive_integer(mode.at("spa_video_format")) && positive_integer(mode.at("planes")),
          "private monitor layout or plane grant unavailable");
 const auto& transport=mode.at("transport");
 observed(transport=="shm" || transport=="dma-buf","private monitor transport unavailable");
 const auto& modifier=mode.at("modifier");
 const bool numeric=modifier.is_number_unsigned() || (modifier.is_number_integer() && modifier>=0);
 observed(numeric || (transport=="shm" && modifier.is_null()),"private monitor modifier observation unavailable");
 matching(transport!="shm" || modifier.is_null(),"private monitor transport and modifier disagree");
}
}

export void compare_screen_admission(const json& baseline, const json& candidate, const json* reference) try {
 for (const auto* fixture : {&baseline,&candidate,reference})
  if (fixture) require_screen_mode(fixture->at("screen_source"));
 const auto& admitted=baseline.at("screen_source");
 same_configuration(admitted,candidate.at("screen_source"),"observed private monitor admissions differ between roles");
 if (reference) same_configuration(reference->at("screen_source"),admitted,"observed private monitor admission changed between pairs");
} catch (const json::exception& error) {
 throw ToolError(std::string("required private monitor admission unavailable: ")+error.what(),2);
}

export std::optional<std::string_view> compare_screen_window(acceptance::wayland::WorkloadStage stage, const json& fixture,
                                                             const json& baseline, const json& candidate) try {
 const auto required=acceptance::wayland::requirements(stage);
 const auto& first=baseline.at("screen_source");
 const auto& second=candidate.at("screen_source");
 if (required.active_capture()) {
  for (const auto* window : {&first,&second})
   for (auto boundary : {"begin","end"}) require_screen_mode(window->at(boundary));
 }
 matching(first==second,"observed private monitor configurations differ at the window boundaries");
 if (!required.active_capture()) return {};
 const auto& admitted=fixture.at("screen_source");
 matching(first.at("begin")==admitted && first.at("end")==admitted,"active private monitor differs from preview admission");
 if (!required.instrumented()) return {};
 const bool dma=fixture.at("screen_source").at("transport")=="dma-buf";
 const auto selected=dma?"screen_dma_d2d":"screen_shm_h2d";
 if (required.advancing_product()) {
  for (const auto* row : {&baseline,&candidate}) {
   const auto& native=row->at("native");
   if (row==&baseline && native.is_null()) continue; // The historical package may predate native sampling.
   if (row==&candidate && stage==acceptance::wayland::WorkloadStage::Analysis && !native.is_object())
    throw ToolError("no candidate observation in the active window",1);
   observed(native.is_object(),"active screen transfer has no native copy observation");
   const auto& copies=native.at("copies");
   const auto& used=copies.at(selected);
   const auto& other=copies.at(dma?"screen_shm_h2d":"screen_dma_d2d");
   const auto& count=used.at("rectangles");
   const auto& bytes=used.at("bytes");
   observed(positive_integer(count) && positive_integer(bytes),"active screen transfer has no matched physical copies");
   observed(other.at("rectangles").is_number_integer() && other.at("bytes").is_number_integer(),
            "opposite screen transport copy observation unavailable");
   matching(other.at("rectangles")==0 && other.at("bytes")==0,"both screen transports copied pixels in the same active window");
   if (stage==acceptance::wayland::WorkloadStage::Analysis) {
    const auto& crop=fixture.at("crop");
    observed(crop.is_array() && crop.size()==4 && positive_integer(crop.at(2)) && positive_integer(crop.at(3)),
             "applied screen crop unavailable");
    const auto width=crop.at(2).get<std::uint64_t>(), height=crop.at(3).get<std::uint64_t>();
    observed(width<=std::numeric_limits<std::uint64_t>::max()/3/height,"applied screen crop byte size is unrepresentable");
    const auto frame_bytes=3*width*height;
    const auto rectangles=count.get<std::uint64_t>(), total=bytes.get<std::uint64_t>();
    observed(used.at("mean_active_bytes_per_copy").is_number(),"active screen bytes per copy unavailable");
    matching(total/rectangles==frame_bytes && total%rectangles==0 && used.at("mean_active_bytes_per_copy")==frame_bytes,
             "active screen copy does not match the applied crop");
   }
  }
 }
 return selected;
} catch (const json::exception& error) {
 throw ToolError(std::string("required private monitor comparison observation unavailable: ")+error.what(),2);
}

// Commit the reference only after both roles and their common workload have matched.
export bool compare_usb_treatment(const std::array<json,2>& reports,CaptureTransport candidate_route,
                                  const std::array<std::string,2>& images,const std::array<std::string,2>& validation_images,json& first) try {
 const auto& restored=reports[1].at("transport_observability").at("restoration_verified");
 observed(restored.is_boolean(),"USB restoration observation unavailable");
 if (!restored.get<bool>()) throw ToolError("USB video driver restoration failed",1);
 for(const auto& report:reports) {
  for(auto boundary:{"platform","after_analysis"}) {
   const auto& sample=report.at(boundary);
   require_live_policy(sample.at("clock_policy"),sample.at("capture_scheduling").at("host"));
  }
 }
 json pair=json::object();
 std::array<json,2> common;
 for (unsigned i=0;i<reports.size();++i) {
  const auto role=i?"candidate":"baseline";
  const auto route=i?candidate_route:CaptureTransport::V4l2;
  const auto& report=reports[i];
  const auto& start=report.at("platform");
  const auto& end=report.at("after_analysis");
  const auto& fixture=report.at("fixture");
  json start_ids=json::array(),end_ids=json::array();
  const auto placement=usb_placement(start,route,start_ids);
  const auto final_placement=usb_placement(end,route,end_ids);
  matching(report.at("capture_scheduling")==start.at("capture_scheduling") && fixture.at("clock_policy")==start.at("clock_policy"),
           std::string(role)+" report differs from its starting observation");
  matching(start_ids==end_ids,std::string(role)+" worker PID/TID changed during analysis");
  same_configuration(placement,final_placement,std::string(role)+" placement or applied policy changed during analysis");
  same_configuration(start.at("clock_policy"),end.at("clock_policy"),std::string(role)+" physical conditions changed during analysis");
  observed(!images[i].empty() && !validation_images[i].empty(),std::string(role)+" immutable image identity unavailable");
  auto& treatment=pair[role];
  treatment={{"runtime_image",images[i]},{"validation_image",validation_images[i]},{"fixture",fixture},{"placement",placement}};
  if(!first.is_null()) same_configuration(first.at(role),treatment,std::string(role)+" observed physical configuration or image changed between pairs");

  // Compare the shared workload and readiness placement, retaining the route-specific
  // request storage, interface bindings and writer roles in the per-role reference.
  auto& workload=common[i];
  workload={{"fixture",fixture},{"placement",placement}};
  auto& camera=workload.at("fixture").at("clock_policy").at("camera");
  for (auto& driver:camera.at("video_drivers")) driver=nullptr;
  for (auto key:{"transport","request_bytes","request_depth","persistent_dma","cuda_registered"}) camera.erase(key);
  workload.at("fixture").at("older_than_period").erase("origin");
  auto& scheduling=workload.at("placement");
  scheduling["workers"]=json::array({placement.at("workers").front()});
  for (auto key:{"usb_control_interface","usb_stream_interface"}) scheduling.at("applied_host").erase(key);
 }
 same_configuration(common[0],common[1],"physical camera, workload, worker reservation, controller or applied policy differs between routes");
 if(first.is_null()) first=std::move(pair);
 return images[0]==images[1] && validation_images[0]==validation_images[1];
} catch (const json::exception& error) {
 throw ToolError(std::string("required USB comparison observation unavailable: ")+error.what(),2);
}
export json usb_overlap(const json& usb) {
 json result;
 for(const auto& [name,metric]:{std::pair{"submission","write_before_final_request"},std::pair{"physical","physical_completion_before_final_request"}}) {
  if(!usb.contains(metric)) return nullptr;
  const auto& sample=usb.at(metric);
  if(!sample.contains("positive") || !sample["positive"].is_number_unsigned() || !sample.contains("count") ||
     !sample["count"].is_number_unsigned() || sample["count"]==0 || sample.value("overflow",true) || sample["positive"]>sample["count"]) return nullptr;
  result[name]={{"positive",sample["positive"]},{"matched",sample["count"]},{"outcome",sample["positive"]==0?"measured_no_overlap":"observed_overlap"}};
 }
 return result;
}
export json capture_notification_distribution(const json& native,std::uint64_t period) {
 constexpr auto name="v4l2_dequeue_to_exact_ingress_acquisition";
 if(!native.is_object() || !native.contains(name) || !native.at(name).is_object()) return nullptr;
 const auto& sample=native.at(name);
 for(auto field:{"count","p95_ns","p99_ns","maximum_observed_ns","deadline_misses","threshold_ns"})
  if(!sample.contains(field) || !sample.at(field).is_number_unsigned()) return nullptr;
 if(!period || sample.at("threshold_ns")!=period || sample.at("count")==0 || sample.value("overflow",false) ||
    sample.at("p95_ns")>sample.at("p99_ns") || sample.at("p99_ns")>sample.at("maximum_observed_ns") ||
    sample.at("deadline_misses")>sample.at("count")) return nullptr;
 return sample;
}
}
