module;
#include "src/common/system/cpu_partition.h"
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstring>
#include <sys/wait.h>
#include <csignal>
#include <unistd.h>
export module mmltk.tools.tests.test_capture_isolation;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.capture_isolation;
import mmltk.tools.capture_run;
import mmltk.tools.capture_comparison;
import mmltk.tools.tool_command;
import mmltk.tools.tests.cpp_test_support;
namespace {
namespace tools=mmltk::tools;
namespace sys=mmltk::common::system;
using tools::testing::require;
void partial_and_conflict() {
 tools::TemporaryDirectory directory("mmltk-capture-settings-");
 const auto first=directory.path()/"first", second=directory.path()/"second";
 tools::write_text(first,"powersave\n"); tools::write_text(second,"auto\n");
 {
  sys::CaptureHostSettings owned;
  owned.set(first,"performance");
  tools::testing::throws([&]{owned.set(directory.path()/"absent","on");});
 }
 require(sys::read_kernel_value(first)=="powersave","partial admission restored",__LINE__);
 sys::CaptureHostSettings owned;
 owned.set(first,"performance");
 owned.set(second,"on");
 tools::write_text(second,"external\n");
 tools::testing::throws([&]{owned.restore();},"ownership conflict");
 require(sys::read_kernel_value(first)=="powersave" && sys::read_kernel_value(second)=="external","uncontested rollback and external owner preserved",__LINE__);
}
void refused_and_applied_writes() {
 tools::TemporaryDirectory directory("mmltk-control-refusal-");
 const auto control=directory.path()/"power";
 tools::write_text(control,"auto");
 sys::CaptureHostSettings owner;
 rlimit original{}; require(::getrlimit(RLIMIT_FSIZE,&original)==0,"snapshot fixture file limit",__LINE__);
 struct sigaction previous{},ignore{};ignore.sa_handler=SIG_IGN;
 require(::sigaction(SIGXFSZ,&ignore,&previous)==0,"suppress fixture size fault",__LINE__);
 const rlimit zero{0,original.rlim_max};
 require(::setrlimit(RLIMIT_FSIZE,&zero)==0,"deny control writes",__LINE__);
 bool refused=false;
 try {owner.set(control,"on");} catch(const std::system_error&) {refused=true;}
 ::setrlimit(RLIMIT_FSIZE,&original);::sigaction(SIGXFSZ,&previous,nullptr);
 require(refused && sys::read_kernel_value(control)=="auto","definite refusal preserved prior bytes",__LINE__);
 tools::write_text(control,"on");owner.restore();
 require(sys::read_kernel_value(control)=="on","later independent write remained owned externally",__LINE__);
 unsigned checks{};
 tools::testing::throws([&]{owner.set(control,"auto",[&]{if(++checks==2) throw std::runtime_error("device readback unavailable");});},"readback unavailable");
 require(sys::read_kernel_value(control)=="auto","write applied before failed identity readback",__LINE__);
 owner.restore();
 require(sys::read_kernel_value(control)=="on","applied control reverted on failed readback",__LINE__);
}
void partition_observations() {
 tools::TemporaryDirectory directory("mmltk-capture-cgroup-");
 const auto leaf=directory.path()/"workers";
 std::filesystem::create_directory(leaf);
 const sys::CaptureCorePlacement placement{.node=1,.workers={4,5,6,7},.reserved={4,5,6,7,12,13,14,15}};
 tools::write_text(directory.path()/"cgroup.type","domain threaded");
 tools::write_text(directory.path()/"cpuset.cpus.effective","0-3,8-11");
 tools::write_text(leaf/"cgroup.type","threaded");
 tools::write_text(leaf/"pids.max","0");
 tools::write_text(leaf/"cpuset.cpus.partition","isolated");
 tools::write_text(leaf/"cpuset.mems.effective","1");
 for (auto name:{"cpuset.cpus.effective","cpuset.cpus.exclusive.effective"}) tools::write_text(leaf/name,"4-7,12-15");
 sys::CpuPartition::inspect(leaf,placement);
 for (const auto& [name,value]:std::array<std::pair<const char*,const char*>,4>{{
      {"cpuset.cpus.partition","isolated invalid (hotplug)"},{"cpuset.cpus.exclusive.effective","4-7"},
      {"cpuset.cpus.effective","4-6,12-14"},{"cpuset.mems.effective","0"}}}) {
  sys::CaptureHostSettings changed;
  changed.set(leaf/name,value);
  tools::testing::throws([&]{sys::CpuPartition::inspect(leaf,placement);},"lost exclusive");
 }
 tools::write_text(directory.path()/"cpuset.cpus.effective","0-7");
 tools::testing::throws([&]{sys::CpuPartition::inspect(leaf,placement);},"lost exclusive");
}
void disconnected_device() {
 tools::TemporaryDirectory directory("mmltk-capture-disconnect-");
 const auto control=directory.path()/"power";
 tools::write_text(control,"auto");
 sys::CaptureHostSettings owner;
 owner.set(control,"on");
 std::filesystem::remove(control);
 tools::write_text(control,"on");
 tools::testing::throws([&]{owner.restore();},"replaced");
 require(sys::read_kernel_value(control)=="on","reconnected device kept its own power policy",__LINE__);
}
namespace fs=std::filesystem;
namespace rt=tools::capture_rt;
using mmltk::common::io::ScopedFd;
struct FixturePartition {
 fs::path leaf;
 bool restored=false;
 sys::CaptureHostSettings controls;
 fs::path path() const{return leaf;}
 void inspect() const {
  if(sys::read_kernel_value(leaf/"cpuset.cpus.partition")!="isolated") throw std::runtime_error("fixture partition invalidated");
 }
 fs::path membership(const fs::path& task) const {
  const auto tid=fs::read_symlink(task).filename().string();
  return sys::read_kernel_value(leaf/("enter-"+tid))=="0" && sys::read_kernel_value(leaf/("leave-"+tid)).empty()?leaf:leaf.parent_path();
 }
 std::array<ScopedFd,2> migration_files(const fs::path& task) {
  const auto tid=fs::read_symlink(task).filename().string();
  std::array<ScopedFd,2> pair;
  int index=0;
  for(const auto prefix:{"enter-","leave-"}) {
   pair[index].reset(::open((leaf/(prefix+tid)).c_str(),O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC,0600));
   require(pair[index++].get()>=0,"open fixture migration file",__LINE__);
  }
  return pair;
 }
 void restore(){controls.restore();restored=true;}
};
struct FixturePolicy {
 // The unprivileged suite observes real scheduling, affinity, locked pages,
 // pidfds and /proc. The packaged admission fixture requires actual SCHED_RR.
 static constexpr int worker_scheduler=SCHED_OTHER,worker_priority=0;
 fs::path dir;
 sys::CaptureHostSettings host,device;
 tools::json facts=tools::json::object();
 void apply(){host.set(dir/"governor","performance");}
 ScopedFd streaming;
 void admit_device(const sys::CapturePlacementRequest& request,int) {
  const auto opened=fs::path("/proc")/std::to_string(request.tid)/"fd"/std::to_string(request.camera_fd);
  if(!fs::equivalent(dir/"camera",opened)) throw std::runtime_error("opened camera was replaced");
  if(streaming.get()<0) {
   streaming.reset(::open(opened.c_str(),O_RDONLY|O_CLOEXEC));
   require(streaming.get()>=0 && ::flock(streaming.get(),LOCK_EX|LOCK_NB)==0,"retain fixture stream lease",__LINE__);
  }
  device.set(dir/"power","on");
 }
 void retire_stream(){streaming.reset();}
 void release_device(){retire_stream();device.restore();}
 void restore(){release_device();host.restore();}
};
struct FixtureWorker {
 ScopedFd socket;
 sys::CapturePlacementRequest request{};
 sys::CapturePacketDescriptors migration;
 int cpu=-1;
 explicit FixtureWorker(sys::CaptureWorkerRole role,int camera) {
  sockaddr_un address{.sun_family=AF_UNIX};
  auto name=tools::env(sys::capture_endpoint_variable);
  require(!name.empty() && name.size()<sizeof(address.sun_path)-1,"fixture supervisor endpoint",__LINE__);
  std::memcpy(address.sun_path+1,name.data(),name.size());
  socket.reset(::socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0));
  require(::connect(socket.get(),reinterpret_cast<sockaddr*>(&address),offsetof(sockaddr_un,sun_path)+1+name.size())==0,"connect production supervisor",__LINE__);
  request.role=role;request.node=0;request.tid=::gettid();request.camera_fd=camera;
  const auto reply=exchange({},migration);
  if(reply.cpu<0) throw std::runtime_error(reply.error.data());
  cpu=reply.cpu;
  require(migration.count==2,"received owned migration files",__LINE__);
  sys::migrate_current_capture_thread(migration.files[0].get());
 }
 sys::CapturePlacementReply exchange(std::span<const int> files,sys::CapturePacketDescriptors& received) {
  sys::send_capture_packet(socket.get(),std::as_bytes(std::span(&request,1)),files);
  sys::CapturePlacementReply reply{};
  require(sys::receive_capture_packet(socket.get(),std::as_writable_bytes(std::span(&reply,1)),received)==sizeof(reply),"receive admission result",__LINE__);
  return reply;
 }
 void ready(const fs::path& dir) {
  cpu_set_t mask;CPU_ZERO(&mask);CPU_SET(cpu,&mask);
  require(::sched_setaffinity(0,sizeof(mask),&mask)==0,"pin real fixture worker",__LINE__);
  require(::mlock(&request,sizeof(request))==0,"lock fixture worker storage",__LINE__);
  tools::write_text(dir/"workers/cgroup.threads",std::to_string(request.tid));
  request.operation=sys::CapturePlacementOperation::Ready;request.locked_bytes=sizeof(request);
  sys::CapturePacketDescriptors received;
  const auto reply=exchange({},received);
  require(reply.cpu==cpu,reply.error.data(),__LINE__);
 }
 void refused_ready() {
  request.operation=sys::CapturePlacementOperation::Ready;request.locked_bytes=1;
  sys::CapturePacketDescriptors received;
  require(exchange({},received).cpu<0,"failed actual membership verification",__LINE__);
 }
 void leave() {
  sys::migrate_current_capture_thread(migration.files[1].get());
  request.operation=sys::CapturePlacementOperation::Leave;
  sys::CapturePacketDescriptors received;
  require(exchange({},received).cpu>=0,"original membership acknowledged",__LINE__);
 }
};
int admission_client(const fs::path& dir,std::string_view scenario) {
 tools::write_text(dir/"workload-started","yes");
 ScopedFd camera(::open((dir/"camera").c_str(),O_RDONLY|O_CLOEXEC));
 if(scenario=="observe") {
  const auto evidence=fs::path(tools::env(sys::capture_evidence_variable));
  fs::create_directory(evidence/"observed.next");
 }
 FixtureWorker readiness(sys::CaptureWorkerRole::Readiness,camera.get());
 if(scenario=="ready-process-death") {readiness.ready(dir);::raise(SIGKILL);}
 if(scenario=="worker-exit" || scenario=="ready-leave") {
  auto writer=std::async(std::launch::async,[&] {
   FixtureWorker worker(sys::CaptureWorkerRole::Writer0,camera.get());
   worker.ready(dir);
   auto file=fs::path(tools::env(sys::capture_evidence_variable))/"observed.json";
   tools::write_text(dir/"observation",file.string());
   const auto workers=tools::read_json(file).at("active_workers");
   require(workers.size()==1 && workers[0].at("tid")==::gettid(),"supervisor admitted the real live task",__LINE__);
   if(scenario=="ready-leave") worker.leave();
   // The thread exits with its control socket still open in the process.
   return std::move(worker.socket);
  });
  auto held=writer.get();
  if(scenario=="worker-exit") for(;;) ::pause();
 }
 if(scenario=="death") ::raise(SIGKILL);
 if(scenario=="invalidation") {
  tools::write_text(dir/"workers/cpuset.cpus.partition","invalid");
  for(;;) ::pause();
 }
 if(scenario=="disconnect") {
  readiness.socket.reset();
  for(;;) ::pause();
 }
 if(scenario=="partial" || scenario=="replace") {
  if(scenario=="replace") {fs::remove(dir/"camera");tools::write_text(dir/"camera","new");}
  auto writer=std::async(std::launch::async,[&] {
   if(scenario=="replace") {
    tools::testing::throws([&]{FixtureWorker refused(sys::CaptureWorkerRole::Writer0,camera.get());},"replaced");
    return;
   }
   FixtureWorker worker(sys::CaptureWorkerRole::Writer0,camera.get());
   worker.refused_ready();
   worker.leave();
  });
  writer.get();
 }
 readiness.request.operation=sys::CapturePlacementOperation::RetireStream;
 if(scenario=="lost-release") {
  sys::migrate_current_capture_thread(readiness.migration.files[1].get());
  require(::shutdown(readiness.socket.get(),SHUT_RD)==0,"discard stream release acknowledgement",__LINE__);
  sys::send_capture_packet(readiness.socket.get(),std::as_bytes(std::span(&readiness.request,1)));
  // Blocking on the independent open description witnesses physical release
  // even when the client never receives an acknowledgement.
  require(::flock(camera.get(),LOCK_EX)==0,"physical stream custody retired after lost reply",__LINE__);
  return 0;
 }
 sys::CapturePacketDescriptors received;
 require(readiness.exchange({},received).cpu>=0 && ::flock(camera.get(),LOCK_EX|LOCK_NB)==0,"acknowledged stream release precedes membership Leave",__LINE__);
 auto sealed=std::async(std::launch::async,[&]{tools::testing::throws([&]{FixtureWorker late(sys::CaptureWorkerRole::Writer0,camera.get());},"no longer accepts");});
 sealed.get();
 readiness.leave();
 if(scenario=="ready-leave") {
  require(::flock(camera.get(),LOCK_UN)==0,"release external retirement witness",__LINE__);
  FixtureWorker next(sys::CaptureWorkerRole::Readiness,camera.get());
  next.ready(dir);
  next.request.operation=sys::CapturePlacementOperation::RetireStream;
  require(next.exchange({},received).cpu>=0,"independent restarted stream retired",__LINE__);
  next.leave();
 }
 return 0;
}
void comparison_evidence() {
 using tools::json;
 const std::string governor="/sys/devices/system/cpu/cpufreq/policy4/scaling_governor";
 const json before={{"capture_controls",{{governor,"powersave"}}},{"cpus",{{"cpu4",{{"governor","powersave"},{"governor_control",governor}}}}}};
 json after=before;
 after["capture_controls"][governor]="performance";after["cpus"]["cpu4"]["governor"]="performance";
 const json host={{"gpu_pci","0000:01:00.0"},{"host_controls",{{governor,{{"before","powersave"},{"applied","performance"}}}}},
                  {"gpu_controls",{{"persistence",{{"before","Disabled"},{"applied","Enabled"}}}}}};
 const json gpu={{"rows","00000000:01:00.0, Disabled, 100, 200\n"}};
 const auto compare=[&](const json& origin,const json& treatment,const json& measurement) {
  auto policy=treatment;rt::compare_capture_policies(host,origin,policy,gpu,measurement);
 };
 const json applied={{"rows","00000000:01:00.0, Enabled, 100, 200\n"}};
 compare(before,after,applied);
 auto wrong=before;wrong["capture_controls"][governor]="userspace";
 tools::testing::throws([&]{compare(wrong,after,applied);},"transition mismatch");
 tools::testing::throws([&]{compare(before,after,gpu);},"transition mismatch");
 tools::testing::throws([&]{compare(before,after,json::object());},"unavailable");
 tools::testing::throws([&]{compare(before,after,{{"rows","00000000:01:00.0, Enabled, 100, 300"}});},"independent configured GPU");
 const std::array reserved{4,12};
 require(sys::capture_irq_route_matches(reserved,"0-3","0-3") && !sys::capture_irq_route_matches(reserved,"0-3","1-3") &&
   !sys::capture_irq_route_matches(reserved,"4","4") && !sys::capture_irq_route_matches(reserved,"",""),
   "endpoint IRQ route must be observed and disjoint",__LINE__);
 require(rt::capture_notification_distribution(json::object(),10).is_null(),"missing distribution unavailable",__LINE__);
 const auto sample=json{{"count",101U},{"p95_ns",5U},{"p99_ns",10U},{"maximum_observed_ns",12U},{"threshold_ns",10U},{"deadline_misses",1U}};
 json measurements={{"v4l2_dequeue_to_exact_ingress_acquisition",sample}};
 require(rt::capture_notification_distribution(measurements,10)==sample,"matched exact-acquisition distribution",__LINE__);
 measurements.begin().value().erase("p99_ns");
 require(rt::capture_notification_distribution(measurements,10).is_null(),"insufficient quantile coverage unavailable",__LINE__);
}
void admission_lifecycle() {
 bool supported=true;
 try {rt::require_capture_thread_events();}
 catch(const tools::ToolError& error) {
  require(error.status==sys::capture_admission_unavailable_exit,"unsupported thread observation is explicit",__LINE__);
  std::cerr<<"capture task lifetime fixtures unavailable: "<<error.what()<<'\n';
  supported=false;
 }
 for(const auto scenario:{"normal","partial","replace","lost-release","observe","preflight","conflict","death","ready-process-death","worker-exit","ready-leave","invalidation","disconnect"}) {
  if(!supported && std::string_view(scenario)!="preflight" && std::string_view(scenario)!="conflict") continue;
  tools::TemporaryDirectory directory("mmltk-worker-lifecycle-");
  const auto dir=directory.path();
  FixturePartition partition{dir/"workers"};fs::create_directory(partition.leaf);
  for(const auto name:{"cpuset.cpus.partition","cpuset.cpus.effective","cpuset.cpus.exclusive.effective","cpuset.mems.effective","cgroup.threads"})
   tools::write_text(partition.leaf/name,std::string_view(name)=="cpuset.cpus.partition"?"isolated":"");
  FixturePolicy policy{dir};
  tools::write_text(dir/"camera","opened");tools::write_text(dir/"governor","ordinary");tools::write_text(dir/"power","auto");
  const auto lease=dir/"custody";
  rt::CaptureRun::create(lease);
  const std::string_view test=scenario;
  const bool conflict=test=="conflict";
  {
  rt::CaptureRun custody(lease);
  tools::ScopedEnvironment observation("MMLTK_CAPTURE_RT_OBSERVE","1");
  const int cpu=::sched_getcpu();
  require(cpu>=0 && cpu<CPU_SETSIZE,"fixture eligible CPU",__LINE__);
  const sys::CaptureCorePlacement placement{.node=0,.workers={cpu,cpu,cpu,cpu},.reserved={cpu}};
  const auto count=::getgroups(0,nullptr);
  require(count>=0,"fixture supplementary group count",__LINE__);
  std::vector<gid_t> groups(count);
  require(::getgroups(count,groups.data())==count,"fixture supplementary group identity",__LINE__);
  rt::Supervisor server(placement,::getuid(),::getgid(),groups,partition,policy);
  auto args=tools::command::self_invocation(tools::command::Command::test_capture_isolation,{"--admission-client",dir.string(),scenario});
  auto argv=tools::detail::argument_pointers(args);
  sigset_t signals,prior;::sigemptyset(&signals);::sigprocmask(SIG_BLOCK,nullptr,&prior);
  auto run=[&]{return rt::settle_capture_reservation(custody,[&] {
   if(test=="preflight" || conflict) {
    partition.controls.set(dir/"governor","reserved");
    if(conflict) tools::write_text(dir/"governor","external");
    throw std::runtime_error("final preflight rejected");
   }
   return server.run(argv.data(),signals,prior,custody);
  },[&]{server.restore();});};
  if(test=="preflight" || conflict) tools::testing::throws(run,conflict?"ownership conflict":"final preflight rejected");
  else if(test=="worker-exit") {
   tools::testing::throws(run,"ready worker lost");
   const auto evidence=tools::read_json(sys::read_kernel_value(dir/"observation"));
   require(evidence.at("active_workers").empty() && !evidence.at("all_four_active").get<bool>(),"withdraw lost role and settle survivors",__LINE__);
  } else if(test=="invalidation") tools::testing::throws(run,"invalidated");
  else if(std::string_view(scenario)=="disconnect") tools::testing::throws(run,"disconnected");
  else if(test=="death" || test=="ready-process-death") {
   require(run()==128+SIGKILL,"preserved actual workload death",__LINE__);
  } else require(run()==0,"supervised workload exit",__LINE__);
  }
  if(conflict) tools::testing::throws([&]{rt::CaptureRun::settle(lease);},"without successful host restoration");
  else require(rt::CaptureRun::settle(lease),"wrapper received actual restoration acknowledgement",__LINE__);
  if(test=="preflight" || conflict) require(!fs::exists(dir/"workload-started"),"failed final preflight prevented workload launch",__LINE__);
  require(partition.restored!=conflict && sys::read_kernel_value(dir/"governor")== (conflict?"external":"ordinary") && sys::read_kernel_value(dir/"power")=="auto","supervisor retired workload before restoring owned controls",__LINE__);
 }
}
}
export int mmltk_tool_test_capture_isolation(int argc,char** argv) {
 if(argc==4 && std::string_view(argv[1])=="--admission-client") return admission_client(argv[2],argv[3]);
 constexpr std::array cases{tools::testing::Case{"capture controls, IRQ route and acquisition distribution",&comparison_evidence},tools::testing::Case{"definite control refusal and applied change with failed readback",&refused_and_applied_writes},tools::testing::Case{"threaded isolation loss and partial effective sibling sets",&partition_observations},
                            tools::testing::Case{"disconnected camera and replacement ownership",&disconnected_device},
                            tools::testing::Case{"capture admission rollback and ownership conflict",&partial_and_conflict},
                            tools::testing::Case{"capture admission, rollback, disconnection, invalidation and abnormal workload exit",&admission_lifecycle}};
 return tools::testing::run_cases(cases,argc,argv);
}
