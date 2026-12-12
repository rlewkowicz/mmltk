module;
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
json gpu_policies(const json& measurement) {
 observed(measurement.contains("rows") && measurement.at("rows").is_string(),"configured GPU controls unavailable");
 json result=json::object();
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
 observed(host.contains("gpu_pci"),"selected GPU PCI identity unavailable");
 auto pci=host.at("gpu_pci").get<std::string>();
 if(pci.size()==12) pci="0000"+pci;
 observed(baseline.contains(pci) && applied.contains(pci),"selected GPU configured controls unavailable");
 if(host.contains("gpu_controls")) normalize(host.at("gpu_controls"),baseline.at(pci),applied.at(pci));
 matching(baseline==applied,"independent configured GPU policy differs");
}
// Compare independent controls while retaining both original observations.
export void compare_usb_treatment(const json& before,const json& after,const std::string& route,json& baseline,json& candidate) {
 for(const auto* run:{&before,&after})
  observed(run->contains("capture_scheduling") && run->contains("after_analysis") && run->at("after_analysis").contains("capture_scheduling"),
           "selected package supplied no compatible capture supervision observation");
 const auto& left=before.at("capture_scheduling");
 const auto& right=after.at("capture_scheduling");
 for(const auto* run:{&before,&after}) {
  const auto& start=run->at("capture_scheduling");
  const auto& end=run->at("after_analysis").at("capture_scheduling");
  observed(start.at("verified")==true && start.at("mode")=="isolated-active" && start.at("irq_route_verified")==true &&
           end.at("verified")==true && end.at("irq_route_verified")==true && start.at("active_workers")==end.at("active_workers"),
           "verified isolated capture roles unavailable");
 }
 observed(left.at("active_workers").size()==1 && right.at("all_four_active")==true &&
          after.at("transport_observability").value("restoration_verified",false),"required USB writers or driver restoration unavailable");
 matching(left.at("reserved")==right.at("reserved") && left.at("worker_cpus")==right.at("worker_cpus") &&
          left.at("controller_observed")==right.at("controller_observed"),"transport treatments used different reservations or controllers");
 auto host_before=left.at("host"), host_after=right.at("host");
 for(auto key:{"uvc_completion","usb_control_interface","usb_stream_interface"}) {host_before.erase(key);host_after.erase(key);}
 matching(host_before==host_after && before.at("platform").at("gpu_configured_clocks")==after.at("platform").at("gpu_configured_clocks"),
          "supervised host or GPU policies differ");
 auto& original=baseline.at("clock_policy").at("camera");
 auto& direct=candidate.at("clock_policy").at("camera");
 observed(original.at("transport")=="V4l2" && direct.at("transport")==route && original.contains("identity") && direct.contains("identity"),
          "negotiated physical camera treatment unavailable");
 for(auto key:{"transport","video_drivers","request_bytes","request_depth","persistent_dma","cuda_registered"}) {original.erase(key);direct.erase(key);}
 matching(original==direct,"physical camera, pixel layout, color or negotiated interval differs");
 baseline.at("older_than_period").erase("origin");
 candidate.at("older_than_period").erase("origin");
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
