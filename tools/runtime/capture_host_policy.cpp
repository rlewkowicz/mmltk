module;
#include "src/common/system/capture_placement_protocol.h"
#include "src/common/system/cpu_partition.h"
#include "src/common/system/cpu_affinity.h"
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <linux/videodev2.h>
#include <linux/kcmp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <cstring>
#include <cerrno>
#include <unistd.h>
export module mmltk.tools.capture_host_policy;
import std;
import mmltk.tools.cpp_support;

namespace mmltk::tools::capture_rt {
namespace fs = std::filesystem;
namespace sys = common::system;
using sys::read_kernel_value;
namespace {
std::vector<int> policy_cpus(const fs::path& control) {
 auto text = read_kernel_value(control);
 std::ranges::replace(text, ' ', ',');
 return sys::parse_cpu_list(text);
}
std::string number_pair(const std::string& text) {
 std::istringstream fields(text);
 unsigned memory{}, graphics{}; char comma{};
 if (!(fields >> memory >> comma >> graphics) || comma != ',' || !memory || !graphics || !(fields >> std::ws).eof()) return {};
 return std::to_string(memory) + "," + std::to_string(graphics);
}
}  // namespace
// File-size limits and disconnected pipes can signal the writing thread.
// Limit the mask to these optional writes and leave any prior signal pending.
export int write_capture_observation(int fd,std::initializer_list<std::string_view> parts) noexcept {
 sigset_t blocked{},previous{},pending{};
 ::sigemptyset(&blocked);
 ::sigaddset(&blocked,SIGXFSZ);
 ::sigaddset(&blocked,SIGPIPE);
 if(const int error=::pthread_sigmask(SIG_BLOCK,&blocked,&previous)) return error;
 int error=0;
 if(::sigpending(&pending)<0) error=errno;
 else {
  for(const auto part:parts) {
   error=try_write_all(fd,part);
   if(error) break;
  }
  const int generated=error==EFBIG?SIGXFSZ:error==EPIPE?SIGPIPE:0;
  if(generated && ::sigismember(&pending,generated)==0) {
   sigset_t only{};
   ::sigemptyset(&only);::sigaddset(&only,generated);
   const timespec immediate{};
   while(::sigtimedwait(&only,nullptr,&immediate)<0 && errno==EINTR) {}
  }
 }
 const int restored=::pthread_sigmask(SIG_SETMASK,&previous,nullptr);
 return error?error:restored;
}
// Each journal owns the pinned controls for one lifetime. Its optional facts
// can disappear at any point without affecting those ownership records.
export class CaptureHostControls final {
public:
 enum class Scope { Run, Device };
 void observe(bool available) noexcept {
  observing_=available;
  run_.facts=nullptr;device_.facts=nullptr;
 }
 template<class Collect>
 void collect(Scope scope,Collect collect_facts) noexcept {
  if(!observing_) return;
  try {collect_facts(group(scope).facts);}
  catch(const std::exception& error) {withdraw(error);}
 }
 void set(Scope scope,const fs::path& control,const std::string& desired,const std::function<void()>& identity={}) {
  const char* key=scope==Scope::Run?"host_controls":"device_controls";
  fs::path path;
  collect(scope,[&](json& facts){
   path=fs::canonical(control);
   static_cast<void>(facts[key]);
  });
  if(auto previous=group(scope).settings.set(control,desired,identity))
   collect(scope,[&](json& facts){facts[key][path.string()]={{"before",*previous},{"applied",desired}};});
 }
 void restore(Scope scope) {
  auto& controls=group(scope);
  if(scope==Scope::Device) controls.facts=nullptr;
  controls.settings.restore();
 }
 template<class Write>
 bool publish(Write write) noexcept {
  if(!observing_) return false;
  try {
   json host=run_.facts.is_null()?json::object():run_.facts;
   if(!device_.facts.is_null()) host.update(device_.facts);
   write(std::move(host));
  } catch(const std::exception& error) {withdraw(error);}
  return observing_;
 }
private:
 void withdraw(const std::exception& error) noexcept {
  observe(false);
  write_capture_observation(STDERR_FILENO,{"capture observation unavailable: ",error.what(),"\n"});
 }
 struct Group {sys::CaptureHostSettings settings;json facts;};
 Group& group(Scope scope) noexcept {return scope==Scope::Run?run_:device_;}
 Group run_,device_;
 bool observing_=false;
};
export class CaptureHostPolicy final {
 using enum CaptureHostControls::Scope;
public:
 explicit CaptureHostPolicy(const sys::CaptureCorePlacement& placement) : placement_(placement) {}
 CaptureHostPolicy(const CaptureHostPolicy&) = delete;
 CaptureHostPolicy& operator=(const CaptureHostPolicy&) = delete;
 ~CaptureHostPolicy() { try { restore(); } catch (const std::exception& error) { std::cerr << "capture host policy restoration: " << error.what() << '\n'; } }
 bool publish(auto write) noexcept {return controls.publish(write);}
 void apply(bool observe) {
  controls.observe(observe);
  const fs::path cpu_root("/sys/devices/system/cpu");
  std::set<fs::path> domains;
  for (int cpu : placement_.reserved) {
   const auto dir = cpu_root / ("cpu" + std::to_string(cpu));
   if (fs::exists(dir / "cpufreq")) domains.insert(fs::canonical(dir / "cpufreq"));
   else controls.collect(Run,[&](json& facts){facts["frequency_unavailable"].push_back(cpu);});
   const auto idle = dir / "cpuidle";
   if (!fs::exists(idle)) {
    controls.collect(Run,[&](json& facts){facts["idle_unavailable"].push_back(cpu);});
    continue;
   }
   for (const auto& state : fs::directory_iterator(idle)) {
    if (state.path().filename() == "state0" || !fs::exists(state.path() / "disable")) continue;
    controls.set(Run,state.path()/"disable","1");
   }
  }
  for (const auto& dir : domains) {
   const auto cpus = policy_cpus(dir / "related_cpus");
   if (!std::ranges::all_of(cpus, [&](int cpu) { return std::ranges::contains(placement_.reserved,cpu); })) {
    controls.collect(Run,[&](json& facts){facts["shared_frequency_domains"].push_back(dir.string());});
    continue;
   }
   auto available = read_kernel_value(dir / "scaling_available_governors");
   std::istringstream values(available); std::string value;
   bool supported = false;
   while (values >> value) supported |= value == "performance";
   const auto preference=dir/"energy_performance_preference";
   const auto choices=dir/"energy_performance_available_preferences";
   if (fs::exists(preference) && fs::exists(choices)) {
    std::istringstream values(read_kernel_value(choices));
    std::string option;
    while (values>>option) if (option=="performance") { controls.set(Run,preference,option); break; }
   }
   controls.collect(Run,[&](json& facts){
    if(!fs::exists(preference) || !fs::exists(choices)) facts["epp_unavailable"].push_back(dir.string());
    if(!supported) facts["performance_governor_unavailable"].push_back(dir.string());
   });
   if (supported && read_kernel_value(dir/"scaling_governor")!="performance") {
    controls.set(Run,dir/"scaling_governor","performance");
   }
   controls.collect(Run,[&](json& facts){
    facts["frequency_domains"][dir.filename().string()]=read_kernel_value(dir/"scaling_governor");
   });
  }
  const fs::path interrupts("/proc/irq");
  const auto housekeeping = sys::allowed_cpu_set();
  for (const auto& item : fs::directory_iterator(interrupts)) {
   const auto control = item.path() / "smp_affinity_list";
   if (!fs::exists(control)) continue;
   const auto previous = sys::parse_cpu_list(read_kernel_value(control));
   auto cpus = previous;
   std::erase_if(cpus, [&](int cpu) { return std::ranges::contains(placement_.reserved,cpu); });
   if (cpus == previous) continue;
   if (cpus.empty()) cpus = housekeeping;
   try { controls.set(Run,control,sys::format_cpu_list(cpus)); }
   catch (const std::system_error& error) {
    if (error.code().value()!=EIO && error.code().value()!=EINVAL && error.code().value()!=EPERM && error.code().value()!=EROFS && error.code().value()!=EACCES) throw;
    controls.collect(Run,[&](json& facts){facts["unmovable_irqs"][item.path().filename().string()]=error.what();});
   }
  }
  const auto runtime = read_kernel_value("/proc/sys/kernel/sched_rt_runtime_us");
  const auto period = read_kernel_value("/proc/sys/kernel/sched_rt_period_us");
  if (std::stoll(runtime) == 0 || std::stoll(period) <= 0) throw ToolError("kernel has no admitted RT bandwidth");
  controls.collect(Run,[&](json& facts){
   facts["rt_runtime_us"]=runtime;facts["rt_period_us"]=period;
   facts["preempt_rt"]=fs::exists("/sys/kernel/realtime")?json(read_kernel_value("/sys/kernel/realtime")):json(nullptr);
   facts["firmware_and_per_cpu_interruptions"]="not bounded by CPU partition";
  });
 }
 void admit_device(const sys::CapturePlacementRequest& request,int thread) {
  // No queued packet can retain the streaming file. The monitor serializes
  // this scoped duplicate with admission sealing and the retirement reply.
  FileDescriptor transferred(static_cast<int>(::syscall(SYS_pidfd_getfd,thread,request.camera_fd,0)));
  const int opened=transferred.get();
  if (opened<0) throw std::system_error(errno,std::generic_category(),"obtain authenticated capture descriptor");
  struct stat device{};
  if (::fstat(opened,&device)<0 || !S_ISCHR(device.st_mode)) throw ToolError("worker did not transfer an opened character device");
  const auto number=fs::path("/sys/dev/char")/(std::to_string(::major(device.st_rdev))+":"+std::to_string(::minor(device.st_rdev)));
  const auto camera=fs::canonical(number);
  FileDescriptor video_identity(::open(camera.c_str(),O_PATH|O_DIRECTORY|O_CLOEXEC));
  if (fs::canonical(camera/"subsystem").filename() != "video4linux") throw ToolError("capture worker did not identify a V4L2 device");
  auto usb = camera;
  while (usb != usb.root_path() && !fs::exists(usb / "idVendor")) usb = usb.parent_path();
  if (usb == usb.root_path()) throw ToolError("capture device has no identifiable USB transport");
  auto pci = usb;
  while (pci != pci.root_path() && !(fs::exists(pci / "driver") && fs::canonical(pci/"driver").filename()=="xhci_hcd")) pci = pci.parent_path();
  if (pci == pci.root_path()) throw ToolError("capture device has no identifiable xHCI controller");
  std::string gpu(request.gpu_pci.data(), strnlen(request.gpu_pci.data(), request.gpu_pci.size()));
  std::ranges::transform(gpu, gpu.begin(), [](unsigned char ch){ return static_cast<char>(std::tolower(ch)); });
  if (!std::regex_match(gpu, std::regex("[0-9a-f]{4,8}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]"))) throw ToolError("invalid selected GPU PCI identity");
  FileDescriptor usb_identity(::open(usb.c_str(),O_PATH|O_DIRECTORY|O_CLOEXEC));
  const auto pin=[](int fd){return fs::path("/proc/self/fd")/std::to_string(fd);};
  v4l2_capability capability{};
  // A disconnected open file cannot answer the live UVC QUERYCAP. Pin the
  // sysfs inode on both sides of that check before authorizing a control.
  if (video_identity.get()<0 || usb_identity.get()<0 || ::ioctl(opened,VIDIOC_QUERYCAP,&capability)<0 ||
      !fs::equivalent(number,pin(video_identity.get())) || !fs::equivalent(usb,pin(usb_identity.get())))
   throw ToolError("opened capture interface disappeared or was replaced");
  if (!gpu_.empty()) {
   if (::syscall(SYS_kcmp,::getpid(),::getpid(),KCMP_FILE,static_cast<unsigned long>(opened),static_cast<unsigned long>(camera_.get()))!=0 ||
       gpu_!=gpu || !fs::equivalent(pin(usb_identity_.get()),pin(usb_identity.get())) ||
       !fs::equivalent(pin(video_identity_.get()),pin(video_identity.get()))) throw ToolError("capture worker device ownership differs");
   return;
  }
  std::set<int> irqs;
  if (fs::is_directory(pci/"msi_irqs")) for (const auto& item : fs::directory_iterator(pci/"msi_irqs")) irqs.insert(std::stoi(item.path().filename().string()));
  else if (fs::exists(pci/"irq")) irqs.insert(std::stoi(read_kernel_value(pci/"irq")));
  if (irqs.empty() || *irqs.begin() <= 0) throw ToolError("xHCI interrupt identity unavailable");
  for (int irq : irqs) {
   const auto effective = read_kernel_value(fs::path("/proc/irq")/std::to_string(irq)/"effective_affinity_list");
   if (!sys::capture_irq_route_matches(placement_.reserved,effective,effective))
    throw ToolError("xHCI interrupt execution overlaps the capture reservation");
   controls.collect(Device,[&](json& facts){facts["xhci_irqs"][std::to_string(irq)]=effective;});
  }
  camera_=std::move(transferred);
  usb_identity_=std::move(usb_identity); video_identity_=std::move(video_identity); gpu_ = gpu;
  controls.collect(Device,[&](json& facts){
   facts["controller"]=pci.filename().string();
   facts["uvc_completion"]="kernel uvcvideo deferred work; individual workqueue execution CPU unavailable";
   facts["gpu_pci"]=gpu;
   facts["usb_device"]=usb.filename().string();
   facts["gpu_application_clocks_mhz"]=nullptr;
  });
  controls.set(Device,pin(usb_identity_.get())/"power/control","on",[&]{
   if(::ioctl(opened,VIDIOC_QUERYCAP,&capability)<0 || !fs::equivalent(number,pin(video_identity_.get())))
    throw ToolError("opened capture device lost during power admission");
  });
  controls.collect(Device,[&](json& facts){facts["usb_power"]=read_kernel_value(usb/"power/control");});
  gpu_uuid_=query("uuid");
  if(!gpu_uuid_.starts_with("GPU-")) {
   controls.collect(Device,[](json& facts){facts["gpu_controls_unavailable"]="selected GPU UUID unavailable";});
   gpu_uuid_.clear();return;
  }
  const auto previous = query("persistence_mode");
  controls.collect(Device,[&](json& facts){facts["prior_gpu_persistence"]=previous;});
  if (previous=="Enabled" || previous=="Disabled") {
   if (previous == "Disabled") apply_gpu({"-pm","1"},persistence_changed_,[&]{return query("persistence_mode");},previous,"Enabled");
   if (query("persistence_mode")!="Enabled") throw ToolError("GPU persistence mode readback failed");
   controls.collect(Device,[&](json& facts){
    facts["gpu_persistence"]="Enabled";
    if(persistence_changed_) facts["gpu_controls"]["persistence"]={{"before",previous},{"applied","Enabled"}};
   });
  } else controls.collect(Device,[](json& facts){facts["gpu_persistence"]=nullptr;});
  prior_clocks_ = number_pair(query("clocks.applications.memory,clocks.applications.graphics"));
  controls.collect(Device,[&](json& facts){facts["prior_gpu_application_clocks_mhz"]=prior_clocks_;});
  if (!prior_clocks_.empty()) {
   const auto result=smi({"--query-supported-clocks=memory,graphics","--format=csv,noheader,nounits"});
   std::istringstream lines(result.out);
   std::pair<unsigned,unsigned> maximum{};
   for (std::string row; result.exit_code==0 && std::getline(lines,row);) {
    const auto value=number_pair(row);
    if (!value.empty()) maximum=std::max(maximum,std::pair{static_cast<unsigned>(std::stoul(value)),static_cast<unsigned>(std::stoul(value.substr(value.find(',')+1)))});
   }
   if (maximum.first) {
    desired_clocks_=std::to_string(maximum.first)+","+std::to_string(maximum.second);
    if (desired_clocks_ != prior_clocks_) apply_gpu({"-ac",desired_clocks_},clocks_changed_,[&]{return number_pair(query("clocks.applications.memory,clocks.applications.graphics"));},prior_clocks_,desired_clocks_);
    if (number_pair(query("clocks.applications.memory,clocks.applications.graphics"))!=desired_clocks_) throw ToolError("GPU applications clock readback failed");
    controls.collect(Device,[&](json& facts){
     facts["gpu_application_clocks_mhz"]=desired_clocks_;
     if(clocks_changed_) facts["gpu_controls"]["application_clocks"]={{"before",prior_clocks_},{"applied",desired_clocks_}};
    });
   }
  }
  controls.collect(Device,[](json& facts){facts["gpu_locked_clock_range"]="no restorable configured range readback";});
 }
 void retire_stream() noexcept {camera_.reset();}
 void release_device() {
  std::string errors;
  auto restore_one = [&](auto action) {
   try { action(); } catch (const std::exception& error) { errors += error.what(); errors += '\n'; }
  };
  if (clocks_changed_) restore_one([&] {
   const auto observed=number_pair(query("clocks.applications.memory,clocks.applications.graphics"));
   if (observed == prior_clocks_) return;
   if (observed != desired_clocks_) throw ToolError("GPU application clocks ownership conflict");
   change({"-ac",prior_clocks_});
   if (number_pair(query("clocks.applications.memory,clocks.applications.graphics"))!=prior_clocks_) throw ToolError("GPU applications clocks restore failed");
  });
  if (persistence_changed_) restore_one([&] {
   const auto current=query("persistence_mode");
   if (current == "Disabled") return;
   if (current != "Enabled") throw ToolError("GPU persistence ownership conflict");
   change({"-pm","0"});
   if (query("persistence_mode")!="Disabled") throw ToolError("GPU persistence restore failed");
  });
  restore_one([&]{controls.restore(Device);});
  clocks_changed_=false; persistence_changed_=false; gpu_uuid_.clear(); gpu_.clear(); prior_clocks_.clear(); desired_clocks_.clear();
  retire_stream();usb_identity_.reset();video_identity_.reset();
  if (!errors.empty()) throw sys::CaptureRestorationError(errors);
 }
 void restore() {
  std::string failures;
  try {release_device();} catch(const std::exception& error) {failures=error.what();}
  try {controls.restore(Run);} catch(const std::exception& error) {failures+=std::string("\n")+error.what();}
  if(!failures.empty()) throw sys::CaptureRestorationError(failures);
 }
private:
 CaptureHostControls controls;
 ProcessResult smi(std::vector<std::string> arguments) const {
  arguments.insert(arguments.begin(),{"/usr/bin/nvidia-smi","-i",gpu_uuid_.empty()?gpu_:gpu_uuid_});
  return tools::capture(arguments,{.timeout=std::chrono::seconds(5)});
 }
 std::string query(const std::string& fields) const {
  const auto result=smi({"--query-gpu="+fields,"--format=csv,noheader,nounits"});
  return result.exit_code ? std::string{} : trim(result.out);
 }
 template<class Observe>
 void apply_gpu(const std::vector<std::string>& arguments,bool& owned,Observe observe,const std::string& previous,const std::string& desired) {
  const auto result=smi(arguments);
  // NVIDIA reports unsupported operations, bad arguments and permission
  // refusals synchronously. Interrupted commands may already have applied.
  owned=result.exit_code==0 || result.timed_out || result.signal!=0 || result.cancelled || result.exit_code==255;
  if(result.exec_errno) owned=false;
  if(owned) {
   const auto current=observe();
   if(current==previous) owned=false;
   if(result.exit_code==0 && current!=desired) throw ToolError("capture GPU control readback failed");
  }
  if(result.exit_code) throw ToolError("capture GPU control failed: "+trim(result.err+result.out));
 }
 void change(const std::vector<std::string>& arguments) const {
  const auto result=smi(arguments);
  if (result.exit_code) throw ToolError("capture GPU control failed: "+trim(result.err+result.out));
 }
 sys::CaptureCorePlacement placement_;
 std::string gpu_,gpu_uuid_, prior_clocks_, desired_clocks_;
 FileDescriptor camera_,usb_identity_,video_identity_;
 bool persistence_changed_=false,clocks_changed_=false;
};
}  // namespace mmltk::tools::capture_rt
