module;
#include "src/common/system/cpu_partition.h"
#include "src/common/system/cpu_affinity.h"
#include <nlohmann/json.hpp>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
export module mmltk.tools.capture_isolation;
import std;
import mmltk.tools.capture_host_policy;
import mmltk.tools.capture_run;
import mmltk.tools.cpp_support;
namespace mmltk::tools::capture_rt {
namespace sys = mmltk::common::system;
namespace support = mmltk::tools;
namespace fs = std::filesystem;
using support::FileDescriptor;
using support::ToolError;
using support::json;
void require(bool ok, const std::string& reason) { if (!ok) throw ToolError(reason); }
int checked(int result, const char* label) { if (result<0) throw std::system_error(errno,std::generic_category(),label); return result; }
std::string status_field(const fs::path& task,const std::string& name) {
 std::ifstream input(task/"status");
 for (std::string line;std::getline(input,line);) if (line.starts_with(name+":")) return support::trim(line.substr(name.size()+1));
 throw ToolError("missing capture thread status "+name);
}
bool descendant(int process,int root) {
 while (process>0 && process!=root) process=std::stoi(status_field(fs::path("/proc")/std::to_string(process),"PPid"));
 return process==root;
}
FileDescriptor thread_exit_event(pid_t tid) {
 // Linux 6.9 PIDFD_THREAD is O_EXCL, including on older build sysroots.
 return FileDescriptor(checked(static_cast<int>(::syscall(SYS_pidfd_open,tid,O_EXCL)),"capture requires PIDFD_THREAD lifetime observation"));
}
export void require_capture_thread_events() {
 try {static_cast<void>(thread_exit_event(::gettid()));}
 catch(const std::system_error& error) {throw ToolError(error.what(),sys::capture_admission_unavailable_exit);}
}
bool exited(int fd) {
 pollfd event{fd,POLLIN,0};
 int result;
 do {result=::poll(&event,1,0);} while(result<0 && errno==EINTR);
 checked(result,"inspect capture task lifetime");
 return result!=0;
}
struct Client {
 FileDescriptor socket, process,task,thread,group;
 fs::path task_path() const {return fs::path("/proc/self/fd")/std::to_string(task.get());}
 int pid=-1, tid=-1, role=-1;
 bool ready=false;
 std::uint64_t locked=0;
};
// exit_files can close the last socket before the task pidfd becomes
// readable. Inspect PF_EXITING only at disconnect/death, on this peer's
// pinned /proc task directory. Its process pidfd owns final settlement.
bool workload_exiting(const Client& client) {
 if(exited(client.process.get())) return true;
 const auto group=fs::path("/proc/self/fd")/std::to_string(client.group.get());
 std::error_code error;
 fs::directory_iterator tasks(group,error),end_tasks;
 bool observed_exiting=false;
 for(;!error && tasks!=end_tasks;tasks.increment(error)) {
  const auto& item=*tasks;
  std::ifstream input(item.path()/"stat");
  std::string record{std::istreambuf_iterator<char>(input),{}};
  const auto end=record.rfind(')');
  if(end==std::string::npos) {
   if(!fs::exists(item.path())) continue;
   return exited(client.process.get());
  }
  // proc_pid_stat(5) fields 3 through 9, following the final ')' in comm.
  std::istringstream values(record.substr(end+1));
  char state{};int ppid{},pgrp{},sid{},tty{},foreground{};unsigned long flags{};
  constexpr unsigned long pf_exiting=0x4UL;
  if(!(values>>state>>ppid>>pgrp>>sid>>tty>>foreground>>flags) || !(flags & pf_exiting)) return false;
  observed_exiting=true;
 }
 return (!error && observed_exiting) || exited(client.process.get());
}
// The wrapper reads the terminal byte only after this supervisor unlocks the
// run. Every acquisition, including the last pre-launch check, shares it.
export template<class Operate,class Restore>
int settle_capture_reservation(CaptureRun& custody,Operate operate,Restore restore) {
 int status{};
 std::exception_ptr failure;
 bool restored=true;
 try {status=operate();}
 catch(const sys::CaptureRestorationError&) {failure=std::current_exception();restored=false;}
 catch(...) {failure=std::current_exception();}
 try {restore();}
 catch(const std::exception& cleanup) {
  custody.complete(false);
  if(failure) {
   try {std::rethrow_exception(failure);}
   catch(const std::exception& original) {
    throw sys::CaptureRestorationError(std::string(original.what())+"; capture restoration: "+cleanup.what());
   }
  }
  throw;
 } catch(...) {custody.complete(false);throw;}
 custody.complete(restored);
 if(failure) std::rethrow_exception(failure);
 return status;
}
export template<class Partition,class HostPolicy> class Supervisor final {
public:
 Supervisor(const sys::CaptureCorePlacement& placement,uid_t uid,gid_t gid,std::vector<gid_t> groups,Partition& partition,HostPolicy& policy)
  : placement_(placement),uid_(uid),gid_(gid),groups_(std::move(groups)),partition_(partition),policy_(policy) {
  listener_.reset(checked(::socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0),"capture service socket"));
  sockaddr_un address{.sun_family=AF_UNIX};
  checked(::bind(listener_.get(),reinterpret_cast<sockaddr*>(&address),sizeof(sa_family_t)),"bind capture service");
  socklen_t len=sizeof(address);
  checked(::getsockname(listener_.get(),reinterpret_cast<sockaddr*>(&address),&len),"identify capture service");
  endpoint_.assign(address.sun_path+1,len - offsetof(sockaddr_un,sun_path)-1);
  checked(::listen(listener_.get(),8),"listen capture service");
  notify_.reset(checked(::inotify_init1(IN_CLOEXEC|IN_NONBLOCK),"capture partition notification"));
  for (const char* name:{"cpuset.cpus.partition","cpuset.cpus.effective","cpuset.cpus.exclusive.effective","cpuset.mems.effective"})
   checked(::inotify_add_watch(notify_.get(),(partition_.path()/name).c_str(),IN_MODIFY|IN_DELETE_SELF|IN_MOVE_SELF),"watch CPU partition");
  hotplug_.reset(checked(::socket(AF_NETLINK,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,NETLINK_KOBJECT_UEVENT),"capture CPU hotplug socket"));
  sockaddr_nl events{.nl_family=AF_NETLINK,.nl_groups=1};
  checked(::bind(hotplug_.get(),reinterpret_cast<sockaddr*>(&events),sizeof(events)),"subscribe to capture CPU hotplug");
  partition_.inspect();

  if(!std::getenv("MMLTK_CAPTURE_RT_OBSERVE")) return;
  char directory[]="/tmp/mmltk-capture-XXXXXX";
  if (!::mkdtemp(directory)) return;
  directory_=directory;
  if(::chmod(directory_.c_str(),0755)<0) {::rmdir(directory);directory_.clear();}
 }
 ~Supervisor() {
  terminate();
  if(directory_.empty()) return;
  std::error_code ignored;
  fs::remove(directory_/"observed.json",ignored);
  fs::remove(directory_/"observed.next",ignored);
  fs::remove(directory_,ignored);
 }
 void restore() {
  terminate();
  std::string failures;
  try { policy_.restore(); } catch(const std::exception& error) {failures=error.what();}
  try { partition_.restore(); } catch(const std::exception& error) {failures+=std::string("\n")+error.what();}
  if(!failures.empty()) throw sys::CaptureRestorationError(failures);
 }
 int run(char** program,const sigset_t& signals,const sigset_t& original,support::capture_rt::CaptureRun& custody) {
  try {policy_.apply();} catch(const sys::CaptureRestorationError&) {throw;} catch(const std::exception& error) {throw ToolError(std::string("capture host policy unavailable: ")+error.what(),sys::capture_admission_unavailable_exit);}
  if (custody.cancelled()) return 143;
  FileDescriptor signal_fd(checked(::signalfd(-1,&signals,SFD_CLOEXEC|SFD_NONBLOCK),"monitor capture signals"));
  FileDescriptor shutdown_deadline(checked(::timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC|TFD_NONBLOCK),"capture shutdown deadline"));
  bool shutting_down=false;
  checked(::prctl(PR_SET_CHILD_SUBREAPER,1),"supervise capture process tree");
  publish();
  std::vector<gid_t> inherited(static_cast<std::size_t>(checked(::getgroups(0,nullptr),"inspect capture supplementary groups")));
  checked(::getgroups(static_cast<int>(inherited.size()),inherited.data()),"read capture supplementary groups");
  std::ranges::sort(inherited);std::ranges::sort(groups_);
  groups_.erase(std::unique(groups_.begin(),groups_.end()),groups_.end());
  bool apply_groups=inherited!=groups_;
  child_=checked(::fork(),"start capture workload");
  if (!child_) {
   if (::setpgid(0,0) || (apply_groups && ::setgroups(groups_.size(),groups_.data())) || ::setresgid(gid_,gid_,gid_) || ::setresuid(uid_,uid_,uid_) || ::prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0) ||
       ::sigprocmask(SIG_SETMASK,&original,nullptr) || ::setenv(sys::capture_endpoint_variable,endpoint_.c_str(),1) || (!directory_.empty() && ::setenv(sys::capture_evidence_variable,directory_.c_str(),1))) {
    ::perror("capture workload setup"); ::_exit(126);
   }
   ::execvp(program[0],program);
   ::perror("capture workload exec"); ::_exit(127);
  }
  if (::setpgid(child_,child_)<0 && errno!=EACCES && errno!=ESRCH) throw std::system_error(errno,std::generic_category(),"own capture process group");
  FileDescriptor process(checked(static_cast<int>(::syscall(SYS_pidfd_open,child_,0)),"observe capture workload exit"));
  for (;;) {
   std::vector<pollfd> waits{{process.get(),POLLIN,0},{signal_fd.get(),POLLIN,0},{notify_.get(),POLLIN,0},{listener_.get(),POLLIN,0},{shutdown_deadline.get(),POLLIN,0},{hotplug_.get(),POLLIN,0},{custody.events(),POLLIN,0}};
   for (const auto& client:clients_) {
    waits.push_back({client.socket.get(),POLLIN,0});
    waits.push_back({client.ready?client.thread.get():-1,POLLIN,0});
    waits.push_back({client.process.get(),POLLIN,0});
   }
   int result;
   do { result=::poll(waits.data(),waits.size(),-1); } while (result<0 && errno==EINTR);
   checked(result,"monitor capture reservation");
   if (waits[0].revents) break;
   bool cancel=false;
   if (waits[6].revents) {
    alignas(inotify_event) std::array<char,512> changes;
    checked(static_cast<int>(::read(custody.events(),changes.data(),changes.size())),"read wrapper cancellation");
    cancel=custody.cancelled();
   }
   if (waits[1].revents || (cancel && !shutting_down)) {
    signalfd_siginfo event{.ssi_signo=SIGTERM};
    if (waits[1].revents) checked(static_cast<int>(::read(signal_fd.get(),&event,sizeof(event))),"read capture shutdown signal");
    ::kill(-child_,shutting_down ? SIGKILL : static_cast<int>(event.ssi_signo));
    if (!shutting_down) {
     shutting_down=true;
     itimerspec grace{};
     grace.it_value.tv_sec=10;
     checked(::timerfd_settime(shutdown_deadline.get(),0,&grace,nullptr),"arm capture shutdown deadline");
    }
   }
   if (waits[2].revents) {
    alignas(inotify_event) std::array<char,4096> events;
    checked(static_cast<int>(::read(notify_.get(),events.data(),events.size())),"read capture partition event");
    partition_.inspect();
   }
   if (waits[4].revents) {
    ::kill(-child_,SIGKILL); ::kill(child_,SIGKILL);
    std::uint64_t expiration{};
    checked(static_cast<int>(::read(shutdown_deadline.get(),&expiration,sizeof(expiration))),"capture shutdown deadline");
   }
   if (waits[5].revents) {
    std::array<char,8192> message{};
    sockaddr_nl sender{}; socklen_t length=sizeof(sender);
    const auto bytes=::recvfrom(hotplug_.get(),message.data(),message.size(),MSG_TRUNC,reinterpret_cast<sockaddr*>(&sender),&length);
    checked(static_cast<int>(bytes),"receive CPU topology event");
    require(static_cast<std::size_t>(bytes)<=message.size(),"capture topology event exceeded receive capacity");
    if (sender.nl_pid==0) {
     const std::string_view event(message.data(),bytes);
     if (event.contains(std::string_view("\0SUBSYSTEM=cpu\0",15))) sys::verify_online_capture_siblings(placement_);
    }
   }
   for (std::size_t i=clients_.size(); i-- > 0;) {
    auto& client=clients_[i];
    const auto base=7+3*i;
    bool keep=true;
    if(waits[base+2].revents) {
     forget(client);
     keep=false;
    } else if(waits[base+1].revents) {
     keep=disconnected(client);
    } else if(waits[base].revents) keep=serve(client);
    if(!keep) clients_.erase(clients_.begin()+static_cast<std::ptrdiff_t>(i));
   }
   if (waits[3].revents) accept();
  }
  stream_sealed_=true;
  policy_.retire_stream();
  // Hold the zombie PID until any inherited process-group members are retired.
  ::kill(-child_,SIGKILL);
  int status{};
  while (::waitpid(child_,&status,0)<0) if (errno!=EINTR) throw std::system_error(errno,std::generic_category(),"reap capture workload");
  child_=-1;
  return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
 }
private:
 void terminate() noexcept {
  stream_sealed_=true;
  policy_.retire_stream();
  // pidfds name actual participating processes even if a fixture started a new
  // process group, or the kernel reused a numerical PID after an earlier exit.
  for (auto& client:clients_) if (client.process.get()>=0) ::syscall(SYS_pidfd_send_signal,client.process.get(),SIGKILL,nullptr,0);
  if (child_>0) {
   ::kill(-child_,SIGKILL); ::kill(child_,SIGKILL);
   while (::waitpid(child_,nullptr,0)<0 && errno==EINTR) {}
   child_=-1;
  }
  for (auto& client:clients_) if (client.process.get()>=0) {
   pollfd wait{client.process.get(),POLLIN,0};
   while (::poll(&wait,1,-1)<0 && errno==EINTR) {}
  }
  clients_.clear();
  publish();
 }
 void accept() {
  FileDescriptor socket(checked(::accept4(listener_.get(),nullptr,nullptr,SOCK_CLOEXEC|SOCK_NONBLOCK),"accept capture worker"));
  ucred peer{}; socklen_t bytes=sizeof(peer);
  checked(::getsockopt(socket.get(),SOL_SOCKET,SO_PEERCRED,&peer,&bytes),"authenticate capture worker");
  if (peer.uid!=uid_ || peer.pid<=0 || clients_.size()>=placement_.workers.size()) return;
  Client client;
  client.socket=std::move(socket); client.pid=peer.pid;
  int identity=-1; bytes=sizeof(identity);
  checked(::getsockopt(client.socket.get(),SOL_SOCKET,SO_PEERPIDFD,&identity,&bytes),"retain connected capture process identity");
  client.process.reset(identity);
  pollfd process{identity,POLLIN,0};
  if(::poll(&process,1,0)!=0 || !descendant(peer.pid,child_) || ::poll(&process,1,0)!=0) return;
  client.group.reset(::open((fs::path("/proc")/std::to_string(peer.pid)/"task").c_str(),O_PATH|O_DIRECTORY|O_CLOEXEC));
  if(client.group.get()<0 || exited(identity)) return;
  clients_.push_back(std::move(client));
 }
 bool serve(Client& client) {
  sys::CapturePlacementRequest request{};
  sys::CapturePacketDescriptors received;
  const auto size=sys::receive_capture_packet(client.socket.get(),std::as_writable_bytes(std::span(&request,1)),received);
  if (size<=0) {
   if (size<0 && (errno==EAGAIN || errno==EINTR)) return true;
   // A vanished admitted worker must never leave running capture in a degraded placement.
   return disconnected(client);
  }
  sys::CapturePlacementReply reply;
  bool finished=false;
  std::array<mmltk::common::io::ScopedFd,2> controls;
  try {
   require(size==sizeof(request) && request.node==placement_.node && static_cast<unsigned>(request.role)<placement_.workers.size(),"invalid capture role or NUMA node");
   const int role=static_cast<int>(request.role), cpu=placement_.workers[role];
   require(request.tid>0 && received.count==0,"invalid capture task or descriptors");
   switch (request.operation) {
    case sys::CapturePlacementOperation::Enter: {
     require(!stream_sealed_ && request.camera_fd>=0,"stream no longer accepts worker registrations");
     require(request.role==sys::CaptureWorkerRole::Readiness || std::ranges::any_of(clients_,[](const auto& entry){return entry.role==static_cast<int>(sys::CaptureWorkerRole::Readiness);}),"writer requires an admitted readiness owner");
     require(client.tid<0 && std::ranges::none_of(clients_,[&](const auto& peer){
      return peer.tid>0 && (peer.pid!=client.pid || peer.role==role || peer.tid==request.tid);
     }),"capture owner, role or TID already occupied");
     pollfd process{client.process.get(),POLLIN,0};
     require(::poll(&process,1,0)==0,"capture process identity expired");
     client.task.reset(checked(::openat(client.group.get(),std::to_string(request.tid).c_str(),O_PATH|O_DIRECTORY|O_CLOEXEC),"retain capture task identity"));
     client.thread=thread_exit_event(request.tid);
     controls=partition_.migration_files(client.task_path());
     policy_.admit_device(request,client.thread.get());
     require(!exited(client.thread.get()) && !exited(client.process.get()) && fs::exists(client.task_path()/"status"),"capture task exited during admission");
     client.tid=request.tid; client.role=role;
     break;
    }
    case sys::CapturePlacementOperation::Ready: {
     require(client.tid==request.tid && client.role==role && !client.ready && request.locked_bytes>0,"capture worker admission sequence invalid");
     partition_.inspect();
     std::istringstream members(sys::read_kernel_value(partition_.path()/"cgroup.threads"));
     std::set<int> actual,registered;
     for (int tid;members>>tid;) actual.insert(tid);
     for(const auto& peer:clients_) if(peer.tid>0) registered.insert(peer.tid);
     require(actual.contains(client.tid) && std::ranges::includes(registered,actual),"capture partition contains a thread without worker admission");
     require(partition_.membership(client.task_path())==partition_.path() && sys::parse_cpu_list(status_field(client.task_path(),"Cpus_allowed_list"))==std::vector<int>{cpu},"capture TID placement changed");
     sched_param params{};
     checked(::sched_getparam(client.tid,&params),"observe capture worker priority");
     require(::sched_getscheduler(client.tid)==HostPolicy::worker_scheduler && params.sched_priority==HostPolicy::worker_priority,"capture TID lacks admitted RT scheduling");
     require(std::stoull(status_field(client.task_path(),"VmLck"))*1024 >= request.locked_bytes,"capture process locked pages below admitted working set");
     require(!exited(client.thread.get()) && partition_.membership(client.task_path())==partition_.path(),"capture task identity expired during verification");
     client.locked=request.locked_bytes; client.ready=true;
     break;
    }
    case sys::CapturePlacementOperation::RetireStream:
     require(request.role==sys::CaptureWorkerRole::Readiness && client.role==role && client.tid==request.tid,"stream release identity mismatch");
     stream_sealed_=true;
     policy_.retire_stream();
     break;
    case sys::CapturePlacementOperation::Leave:
     require(request.role!=sys::CaptureWorkerRole::Readiness || !client.ready || stream_sealed_,"ready capture owner must retire its stream before leaving");
     require(client.tid==request.tid && client.role==role,"capture worker release identity mismatch");
     require(partition_.membership(client.task_path())==partition_.path().parent_path(),"capture task did not restore original membership");
     forget(client); finished=true;
     break;
    default: throw ToolError("unknown capture placement request");
   }
   reply.cpu=cpu;
  } catch (const sys::CaptureRestorationError&) {throw;} catch (const std::exception& error) {
   std::snprintf(reply.error.data(), reply.error.size(),"%s",error.what());
   if (client.tid<0 && std::ranges::none_of(clients_,[](const auto& entry){return entry.tid>0;})) release_device();
   finished=client.tid<0;
  }
  publish();
  const std::array files{controls[0].get(),controls[1].get()};
  try {
   sys::send_capture_packet(client.socket.get(),std::as_bytes(std::span(&reply,1)),
      reply.cpu>=0 && request.operation==sys::CapturePlacementOperation::Enter ? std::span<const int>(files) : std::span<const int>{});
  } catch(const std::exception&) {return disconnected(client);}
  return !finished;
 }
 void release_device() {
  policy_.release_device();
  stream_sealed_=false;
 }
 void forget(Client& client) {
  client.tid=-1;client.role=-1;client.ready=false;
  if(std::ranges::none_of(clients_,[](const auto& peer){return peer.tid>0;})) release_device();
  publish();
 }
 bool disconnected(Client& client) {
  if(client.tid<0) return false;
  if(workload_exiting(client)) {
   client.ready=false;
   client.socket.reset();
   publish();
   return true; // wait for the exact process pidfd, retaining device controls
  }
  if(client.ready) {
   client.ready=false;
   publish();
   throw ToolError("capture ready worker lost while its workload was live");
  }
  const auto group=fs::exists(client.task_path()/"cgroup")?partition_.membership(client.task_path()):fs::path{};
  require(group.empty() || group==partition_.path().parent_path(),"capture worker disconnected inside isolated partition");
  forget(client);
  return false;
 }
 void publish() noexcept {
  if(directory_.empty()) return;
  try {write_observation();} catch(const std::exception& error) {
   std::error_code ignored;
   fs::remove(directory_/"observed.json",ignored);
   std::cerr<<"capture observation unavailable: "<<error.what()<<'\n';
  }
 }
 void write_observation() {
  json workers=json::array();
  for (const auto& worker:clients_) if (worker.ready) workers.push_back({{"role",worker.role},{"pid",worker.pid},{"tid",worker.tid},{"cpu",placement_.workers[worker.role]},
   {"scheduler",HostPolicy::worker_scheduler},{"priority",HostPolicy::worker_priority},{"numa_node",placement_.node},{"locked_bytes",worker.locked}});
  const json evidence={{"mode","isolated-active"},{"partition",partition_.path().string()},{"reserved",placement_.reserved},{"worker_cpus",placement_.workers},{"node",placement_.node},
   {"active_workers",workers},{"all_four_active",workers.size()==placement_.workers.size()},{"host",policy_.facts}};
  std::ofstream file(directory_/"observed.next");
  file<<evidence.dump()<<'\n'; file.close();
  require(bool(file),"write verified capture placement");
  checked(::chmod((directory_/"observed.next").c_str(),0644),"publish capture evidence permissions");
  fs::rename(directory_/"observed.next",directory_/"observed.json");
 }
 sys::CaptureCorePlacement placement_;
 uid_t uid_; gid_t gid_; std::vector<gid_t> groups_;
 Partition& partition_;
 HostPolicy& policy_;
 FileDescriptor listener_,notify_,hotplug_;
 fs::path directory_;
 std::string endpoint_;
 bool stream_sealed_=false;
 pid_t child_=-1;
 std::vector<Client> clients_;
};
}
export int mmltk_tool_capture_isolation(int argc,char** argv) {
 using namespace mmltk::tools::capture_rt;
 require(argc>=7 && std::string_view(argv[5])=="--","capture isolation requires UID GID GROUPS NUMA_NODE -- PROGRAM");
 require(::geteuid()==0,"capture RT supervisor requires its privileged container");
 const auto uid=static_cast<uid_t>(std::stoul(argv[1])),gid=static_cast<gid_t>(std::stoul(argv[2]));
 require(uid!=static_cast<uid_t>(-1) && gid!=static_cast<gid_t>(-1),"invalid capture workload identity");
 std::vector<gid_t> groups;
 std::istringstream group_list(argv[3]);
 for (std::string text;std::getline(group_list,text,',');) {
  gid_t group{};
  const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),group);
  require(error==std::errc{} && end==text.data()+text.size() && group!=static_cast<gid_t>(-1),"invalid capture workload supplementary group");
  groups.push_back(group);
 }
 const auto node=std::stoi(argv[4]);
 sigset_t signals,original;
 ::sigemptyset(&signals); for (int sig:{SIGINT,SIGHUP,SIGTERM,SIGQUIT}) ::sigaddset(&signals,sig);
 checked(::sigprocmask(SIG_BLOCK,&signals,&original),"arm capture supervisor shutdown");
 support::capture_rt::CaptureRun custody;
 FileDescriptor lock;
 std::unique_ptr<sys::CpuPartition> partition;
 std::unique_ptr<CaptureHostPolicy> policy;
 std::unique_ptr<Supervisor<sys::CpuPartition,CaptureHostPolicy>> supervisor;
 return settle_capture_reservation(custody,[&] {
  try {
   require_capture_thread_events();
   lock.reset(checked(::open("/sys/devices/system/cpu/online",O_RDONLY|O_CLOEXEC),"capture host lease"));
   checked(::flock(lock.get(),LOCK_EX|LOCK_NB),"acquire exclusive host capture policy lease");
   const auto topology=sys::NumaTopology::Capture();
   const auto placement=sys::resolve_placement(topology,-1,node);
   const auto cores=sys::select_capture_cores(topology,placement);
   sys::verify_online_capture_siblings(cores);
   partition=std::make_unique<sys::CpuPartition>(sys::unified_cgroup(::gettid()),cores);
   policy=std::make_unique<CaptureHostPolicy>(cores);
   supervisor=std::make_unique<Supervisor<sys::CpuPartition,CaptureHostPolicy>>(cores,uid,gid,groups,*partition,*policy);
   sys::verify_online_capture_siblings(cores);
  } catch(const sys::CaptureRestorationError&) {throw;}
  catch(const std::exception& error) {
   throw ToolError(std::string("capture RT unavailable: ")+error.what(),sys::capture_admission_unavailable_exit);
  }
  return supervisor->run(argv+6,signals,original,custody);
 },[&] {
  if(supervisor) supervisor->restore();
  else if(partition) partition->restore();
 });
}
