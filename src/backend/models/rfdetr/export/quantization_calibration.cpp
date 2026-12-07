// RF-DETR TensorRT deployment algorithm. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
#define ONNX_NAMESPACE mmltk_onnx
#include "quantization_calibration.h"
#include "quantization_probe.h"
#include "quantization_plan.h"
#include "precision_graph.h"
#include <onnx/checker.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <set>
#include <stdfloat>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
using Half=std::float16_t;
using Vectors=std::map<std::string,std::vector<double>>;
constexpr double half_max=65504.0, minimum_step=0x1p-14;
Half activation_step(double maximum) {
 if (!std::isfinite(maximum) || maximum<0 || maximum/127>half_max) throw std::invalid_argument("calibration activation range cannot fit a finite FP16 scale");
 return static_cast<Half>(std::max(maximum/127,minimum_step));
}
struct PackedWeight {
 std::string values;
 std::vector<Half> scales;
};
PackedWeight quantize_weight(const Tensor& tensor,int axis) {
 if (axis<0 || axis>=tensor.dims_size() || tensor.dims(axis)<=0) throw std::invalid_argument("invalid quantized weight axis: "+tensor.name());
 const FloatingElements data(tensor);
 const auto channels=static_cast<std::size_t>(tensor.dims(axis));
 if (!data.size()) throw std::invalid_argument("empty quantized weight: "+tensor.name());
 std::size_t inner=1;
 for (auto d=axis+1;d<tensor.dims_size();++d) inner*=tensor.dims(d);
 std::vector<float> maxima(channels);
 // The bias probe casts the smoothed FP32 weight to half before measuring it.
 // Emission reads the independently smoothed half tensor via the same path.
 const auto value=[&](std::size_t i){return static_cast<float>(static_cast<Half>(data[i]));};
 const auto channel=[&](std::size_t i){return i/inner%channels;};
 for (std::size_t i=0;i<data.size();++i) {
  const float v=value(i);
  if (!std::isfinite(v)) throw std::invalid_argument("nonfinite quantized weight: "+tensor.name());
  auto& peak=maxima[channel(i)];peak=std::max(peak,std::abs(v));
 }
 PackedWeight result;
 for(float m:maxima) result.scales.push_back(static_cast<Half>(std::max(m/127.F,static_cast<float>(minimum_step))));
 result.values.resize(data.size());
 for(std::size_t i=0;i<data.size();++i) {
  const float quotient=value(i)/static_cast<float>(result.scales[channel(i)]);
  // std::round uses ties away from zero; the reference rounds ties to even.
  const int lower=static_cast<int>(std::floor(quotient));
  const float fraction=quotient-lower;
  const int rounded=lower+(fraction>0.5F || (fraction==0.5F && lower%2!=0));
  result.values[i]=std::bit_cast<char>(static_cast<std::int8_t>(std::clamp(rounded,-127,127)));
 }
 return result;
}
Node operation(std::string type,std::string name,std::initializer_list<std::string> inputs,std::string output) {
 Node node;
 node.set_name(std::move(name));node.set_op_type(std::move(type));node.add_output(std::move(output));
 for (const auto& input:inputs) node.add_input(input);
 return node;
}
void integer_attribute(Node& node,const char* name,std::int64_t value) {
 auto* attr=node.add_attribute();
 attr->set_type(Attribute::INT);attr->set_name(name);attr->set_i(value);
}
class Builder {
public:
 explicit Builder(Graph& graph):g(graph),names_(tensor_names(g)) {
  for(const auto& node:g.node()) names_.insert(node.name());
 }
 std::string name(std::string stem) {return unique_name(std::move(stem),names_);}
 template<class T> std::string initializer(std::string stem,int type,std::span<const T> values,std::span<const std::int64_t> shape) {
  auto* tensor=g.add_initializer();tensor->set_name(name(std::move(stem)));tensor->set_data_type(type);
  for(auto d:shape) tensor->add_dims(d);
  tensor->set_raw_data(values.data(),values.size_bytes());
  return tensor->name();
 }
 template<class T> std::string scalar(std::string stem,int type,T value) {return initializer(std::move(stem),type,std::span<const T>(&value,1),{});}
 std::string dims(std::string stem,std::initializer_list<std::int64_t> values) {
  return append_integers(g,name(std::move(stem)),{values.begin(),values.size()}).name();
 }
 std::string node(const char* type,const std::string& stem,std::initializer_list<std::string> inputs) {
  auto output=name(stem);
  *g.add_node()=operation(type,name(output+"_node"),inputs,output);
  return output;
 }
 std::string reduction(const char* type,const std::string& stem,std::initializer_list<std::string> inputs) {
  auto out=node(type,stem,inputs);
  integer_attribute(*g.mutable_node(g.node_size()-1),"keepdims",0);
  return out;
 }
 std::string guarded(const std::string& x,const std::string& inf) {
  const auto abs=node("Abs",x+"__abs",{x}), nan=node("IsNaN",x+"__isnan",{x});
  return node("Where",x+"__guarded",{nan,inf,abs});
 }
 Graph& g;
private:
 Names names_;
};
struct Norm {
 std::string name,output;
 std::vector<std::string> projections;
 std::size_t channels;
};
std::vector<Norm> smoothable(const Model& model,const Int8Plan& plan) {
 const auto& graph=model.graph();
 const Index index(graph);
 const bool native=native_trace(model);
 Names exposed,planned;
 for (const auto& w:plan.weighted()) planned.insert(w.node);
 visit_graphs(graph,[&](const Graph& child){
  if (&child==&graph) return;
  for(const auto& n:child.node()) exposed.insert(n.input().begin(),n.input().end());
  for(const auto& out:child.output()) exposed.insert(out.name());
 });
 std::vector<Norm> result;
 for (const auto& n:graph.node()) {
  if (n.op_type()!="LayerNormalization" || !standard_domain(n.domain()) || n.input_size()!=3 || n.output_size()<1 || !index.unique_position(n.name()) || integer(n,"axis",-1)!=-1) continue;
  const auto origin=native_origin(n);
  if (!(native ? origin && encoder_region(origin->module,true) : encoder_region(n.name(),false))) continue;
  const auto& output=n.output(0);
  if(index.is_output(output) || exposed.contains(output)) continue;
  const auto* scale=index.constant(n.input(1)), *bias=index.constant(n.input(2));
  if(!scale || !bias || scale->dims_size()!=1 || scale->dims(0)<=0 || !std::ranges::equal(scale->dims(),bias->dims())) continue;
  Norm norm{n.name(),output,{},std::size_t(scale->dims(0))};
  bool selected=false;
  for(const auto [reader,slot]:index.readers(output)) {
   const auto* w=reader->input_size()==2 ? index.constant(reader->input(1)) : nullptr;
   if(slot!=0 || reader->op_type()!="MatMul" || !standard_domain(reader->domain()) || !index.unique_position(reader->name()) || !w || w->dims_size()!=2 || w->dims(0)!=scale->dims(0) || w->dims(1)<=0) {
    selected=false;break;
   }
   selected|=planned.contains(reader->name());
   norm.projections.push_back(reader->name());
  }
  if(selected) result.push_back(std::move(norm));
 }
 return result;
}
struct Probes {
 CalibrationReader& reader;
 int device;
 cudaStream_t stream;
 const CalibrationProgress& progress;
 std::stop_token stop;
 Vectors maxima(const Model& model,const std::map<std::string,std::int64_t>& channels, CalibrationPass pass) const {
  if(channels.empty()) return {};
  Model probe=model;Builder build(*probe.mutable_graph());
  auto inf=build.scalar("probe_inf",Tensor::FLOAT,std::numeric_limits<float>::infinity());
  const auto by_channel=std::ranges::any_of(channels,[](const auto& entry){return entry.second!=0;});
  const auto axis=by_channel?build.dims("probe_rows_axis",{0}):std::string{};
  std::vector<ProbeOutput> outputs;
  Vectors values;
  for(const auto& [input,width]:channels) {
   auto x=input;
   if(width) {
    const auto dims=build.dims(input+"__rows_shape",{-1,width});
    x=build.node("Reshape",input+"__rows",{input,dims});
   }
   auto guarded=build.guarded(x,inf);
   if(width) outputs.push_back({build.reduction("ReduceMax",input+"__channel_max",{guarded,axis}),{width}});
   else outputs.push_back({build.reduction("ReduceMax",input+"__absmax",{guarded}),{}});
   values[input].resize(outputs.back().elements());
  }
  std::size_t images=0;
  run_calibration_probe(std::move(probe),outputs,reader,device,stream,stop,[&](std::span<const float> data,std::size_t real){
   for(auto& [name,maxima]:values) {
    for(auto& m:maxima) {
     const auto next=data.front();data=data.subspan(1);
     if(!std::isfinite(next)) throw std::invalid_argument("nonfinite calibration maximum for "+name);
     m=std::max(m,double(next));
    }
   }
   images+=real;
   if(progress) progress(pass,images,reader.size());
  });
  return values;
 }
 struct MeanInput {std::int64_t channels;Half step;};
 using Means=std::map<std::string,std::array<std::vector<double>,2>>;
 Means means(const Model& model,const std::map<std::string,MeanInput>& inputs) const {
  if(inputs.empty()) return {};
  Model probe=model;Builder build(*probe.mutable_graph());
  auto axis=build.dims("probe_means_axis",{1});
  auto zero=build.scalar("probe_zero",Tensor::INT8,std::int8_t{0});
  const auto batch=reader.input().graph_batch;
  std::vector<ProbeOutput> outputs;
  Means sums;
  for(const auto& [x,measure]:inputs) {
   auto shape=build.dims(x+"__shape",{batch,-1,measure.channels});
   auto step=build.scalar(x+"__step",Tensor::FLOAT,static_cast<float>(measure.step));
   auto rows=build.node("Reshape",x+"__rows",{x,shape});
   auto q=build.node("QuantizeLinear",x+"__int8",{rows,step,zero});
   auto dq=build.node("DequantizeLinear",x+"__dequantized",{q,step,zero});
   for(const auto& values:{rows,dq}) outputs.push_back({build.reduction("ReduceMean",values+"__mean",{values,axis}),{batch,measure.channels}});
   for(auto& sum:sums[x]) sum.resize(measure.channels);
  }
  std::size_t images=0;
  run_calibration_probe(std::move(probe),outputs,reader,device,stream,stop,[&](std::span<const float> values,std::size_t real){
   for(auto& [name,pair]:sums) for(auto& sum:pair) {
    for(std::size_t i=0;i<real;++i) for(std::size_t c=0;c<sum.size();++c) {
     auto v=values[i*sum.size()+c];
     if(!std::isfinite(v)) throw std::invalid_argument("nonfinite calibration mean: "+name);
     sum[c]+=double(v);
    }
    values=values.subspan(std::size_t(batch)*sum.size());
   }
   images+=real;
   if(progress) progress(CalibrationPass::Biases,images,reader.size());
  });
  for(auto& [name,pair]:sums) for(auto& sum:pair) for(auto& v:sum) v/=reader.size();
  return sums;
 }
};
template<class F> void visit_norm_terms(const Index& index,const Norm& norm,const F& fn) {
 const auto& n=index.require_operation(norm.name);
 if(n.op_type()!="LayerNormalization" || n.input_size()!=3 || n.output_size()<1) throw std::invalid_argument("missing smoothing LayerNormalization: "+norm.name);
 const auto& output=n.output(0);
 const auto readers=index.readers(output);
 if(readers.size()!=norm.projections.size()) throw std::invalid_argument("smoothing readers changed: "+norm.name);
 for(int slot:{1,2}) {
  const auto* value=index.constant(n.input(slot));
  if(!value || value->dims_size()!=1 || std::size_t(value->dims(0))!=norm.channels) throw std::invalid_argument("missing smoothing parameter: "+norm.name);
  fn(n,slot,*value,std::size_t{1},false);
 }
 for(const auto& name:norm.projections) {
  const auto& reader=index.require_operation(name);
  if(reader.op_type()!="MatMul" || reader.input_size()!=2 || reader.input(0)!=output) throw std::invalid_argument("missing smoothing projection: "+name);
  const auto* w=index.constant(reader.input(1));
  if(!w || w->dims_size()!=2 || std::size_t(w->dims(0))!=norm.channels || w->dims(1)<=0) throw std::invalid_argument("invalid smoothing weights: "+name);
  fn(reader,1,*w,std::size_t(w->dims(1)),true);
 }
}
Vectors smoothing_scales(const Model& model,const std::vector<Norm>& norms,const Probes& probes) {
 const Index index(model.graph());
 std::map<std::string,std::int64_t> channels;
 for(const auto& n:norms) channels.emplace(n.output,n.channels);
 auto maxima=probes.maxima(model,channels,CalibrationPass::Smoothing);
 Vectors result;
 for(const auto& n:norms) {
  check_calibration_stop(probes.stop);
  auto& scales=maxima.at(n.output);
  std::vector<double> weights(n.channels);
  visit_norm_terms(index,n,[&](const Node&,int,const Tensor& t,std::size_t width,bool projection){
   if(!projection) return;
   FloatingElements values(t);
   for(std::size_t i=0;i<values.size();++i) {
    auto& w=weights[i/width];const double x=std::abs(values[i]);
    w=std::isfinite(x)?std::max(w,x):x;
   }
  });
  double logs=0;
  for(std::size_t c=0;c<n.channels;++c) {
   scales[c]=scales[c]>0 && weights[c]>0 ? std::sqrt(scales[c])/std::sqrt(weights[c]) : 1;
   logs+=std::log(scales[c]);
  }
  const double mean=std::exp(logs/n.channels);
  for(auto& s:scales) s/=mean;
  bool fits=true;
  visit_norm_terms(index,n,[&](const Node&,int,const Tensor& t,std::size_t width,bool projection){
   FloatingElements values(t);
   for(std::size_t i=0;fits && i<values.size();++i) {
    const double x=projection ? values[i]*scales[i/width] : values[i]/scales[i];
    fits=std::abs(x)<half_max;
   }
  });
  if(fits) result.emplace(n.name,std::move(scales));
 }
 return result;
}
class Replacements {
public:
 explicit Replacements(Graph& graph):graph_(graph),index(graph),names_(tensor_names(graph)) {}
 template<class F> void replace(const Node& node,int slot,const Tensor& old,const char* suffix,const F& transform) {
  const FloatingElements values(old);
  Tensor tensor;tensor.set_name(unique_name(node.input(slot)+suffix,names_));tensor.set_data_type(old.data_type());
  tensor.mutable_dims()->CopyFrom(old.dims());
  auto* raw=tensor.mutable_raw_data();raw->resize(values.width()*values.size());
  for(std::size_t i=0;i<values.size();++i) {
   double v=transform(double(values[i]),i);
   auto* destination=raw->data()+values.width()*i;
   if(old.data_type()==Tensor::FLOAT) {const float x=static_cast<float>(v);std::memcpy(destination,&x,sizeof(x));}
   else {const Half x=static_cast<Half>(v);std::memcpy(destination,&x,sizeof(x));}
  }
  replaced_.insert(node.input(slot));
  swaps_.push_back({*index.unique_position(node.name()),slot,std::move(tensor)});
 }
 void finish() {
  for(auto& [pos,slot,tensor]:swaps_) {
   graph_.mutable_node(pos)->set_input(slot,tensor.name());
   graph_.add_initializer()->Swap(&tensor);
  }
  drop_unread_initializers(graph_,std::move(replaced_));
 }
private:
 Graph& graph_;
public:
 Index index;
private:
 Names names_,replaced_;
 struct Swap {int pos,slot;Tensor value;};
 std::vector<Swap> swaps_;
};
void apply_smoothing(Model& model,const std::vector<Norm>& norms,const Vectors& scales,std::stop_token stop) {
 Replacements edit(*model.mutable_graph());
 for(const auto& n:norms) {
  if(!scales.contains(n.name)) continue;
  check_calibration_stop(stop);
  const auto& s=scales.at(n.name);
  visit_norm_terms(edit.index,n,[&](const Node& node,int slot,const Tensor& t,std::size_t width,bool projection){
   edit.replace(node,slot,t,"_smoothed",[&](double v,std::size_t i){return projection ? v*s[i/width] : v/s[i];});
  });
 }
 edit.finish();
}
Vectors bias_shifts(const Model& model,const std::vector<MlpBias>& biases,const std::map<std::string,double>& ranges,const Probes& probes) {
 const Index index(model.graph());
 std::map<std::string,Probes::MeanInput> inputs;
 for(const auto& bias:biases) {
  const auto& n=index.require_operation(bias.projection);
  const auto& x=n.input(0);
  inputs.emplace(x,Probes::MeanInput{index.constant(n.input(1))->dims(0),activation_step(ranges.at(x))});
 }
 const auto means=probes.means(model,inputs);
 Vectors result;
 for(const auto& bias:biases) {
  check_calibration_stop(probes.stop);
  const auto& n=index.require_operation(bias.projection);
  const auto& w=*index.constant(n.input(1));
  const FloatingElements values(w);
  const auto packed=quantize_weight(w,1);
  const auto& [plain,rounded]=means.at(n.input(0));
  const auto columns=packed.scales.size();
  auto& shifts=result[bias.add];shifts.resize(columns);
  std::vector<double> original(columns);
  for(std::size_t i=0;i<values.size();++i) {
   const auto r=i/columns,c=i%columns;
   const double weight=double(std::bit_cast<std::int8_t>(packed.values[i]))*double(packed.scales[c]);
   shifts[c]+=rounded[r]*weight;
   original[c]+=plain[r]*double(values[i]);
  }
  for(std::size_t c=0;c<columns;++c) shifts[c]-=original[c];
 }
 return result;
}
void apply_biases(Model& model,const std::vector<MlpBias>& biases,const Vectors& shifts) {
 Replacements edit(*model.mutable_graph());
 for(const auto& bias:biases) {
  const auto& add=edit.index.require_operation(bias.add);
  const auto& x=edit.index.require_input(bias.add,bias.slot);
  const auto& shift=shifts.at(bias.add);
  const auto* t=edit.index.constant(x);
  if(add.op_type()!="Add" || !t || t->dims_size()!=1 || std::size_t(t->dims(0))!=shift.size()) throw std::invalid_argument("missing bias to correct: "+bias.add);
  edit.replace(add,bias.slot,*t,"_int8_corrected",[&](double v,std::size_t i){return v-shift[i];});
 }
 edit.finish();
}
void insert_qdq(Model& model,const Int8Plan& plan,const std::map<std::string,double>& ranges,std::stop_token stop) {
 auto& graph=*model.mutable_graph();
 const Index index(graph);
 Builder build(graph);
 struct Placement { std::vector<Node> before; std::vector<std::pair<int,std::string>> bindings; };
 std::map<int,Placement> placements;
 Names replaced;
 const auto zero=build.scalar("int8_zero_point",Tensor::INT8,std::int8_t{0});
 std::map<int,std::vector<const ActivationSlot*>> ordered;
 for(const auto& s:plan.activations()) {
  (void)index.require_input(s.node,s.slot);
  ordered[*index.unique_position(s.node)].push_back(&s);
 }
 std::map<std::string,std::pair<std::string,Half>> shared;
 for(auto& [position,slots]:ordered) {
  std::ranges::sort(slots,{},&ActivationSlot::slot);
  for(const auto* s:slots) {
   const auto& input=index.require_input(s->node,s->slot);
   const Half step=activation_step(ranges.at(s->tensor));
   auto [pair,fresh]=shared.try_emplace(input);
   auto& placement=placements[position];
   if(fresh) {
    const auto scale=build.scalar(input+"_int8_scale",Tensor::FLOAT16,step);
    const auto q=build.name(input+"_int8"),dq=build.name(input+"_dequantized");
    placement.before.push_back(operation("QuantizeLinear",build.name(q+"_Q"),{input,scale,zero},q));
    placement.before.push_back(operation("DequantizeLinear",build.name(dq+"_DQ"),{q,scale,zero},dq));
    pair->second={dq,step};
   } else if(pair->second.second!=step) throw std::invalid_argument("different calibration scales resolve to one FP16 input: "+input);
   placement.bindings.emplace_back(s->slot,pair->second.first);
  }
 }
 for(const auto& weight:plan.weighted()) {
  check_calibration_stop(stop);
  const auto& input=index.require_input(weight.node,1);
  const auto* t=index.constant(input);
  if(!t || t->data_type()!=Tensor::FLOAT16) throw std::invalid_argument("missing FP16 deployment weight: "+weight.node);
  auto packed=quantize_weight(*t,weight.axis);
  const auto values=build.initializer(input+"_int8",Tensor::INT8,std::span<const char>(packed.values),{t->dims().data(),std::size_t(t->dims_size())});
  const std::array dims{static_cast<std::int64_t>(packed.scales.size())};
  const auto scale=build.initializer(input+"_int8_scale",Tensor::FLOAT16,std::span<const Half>(packed.scales),dims);
  std::string zeros(packed.scales.size(),'\0');
  const auto point=build.initializer(values+"_zero_point",Tensor::INT8,std::span<const char>(zeros),dims);
  auto dq=build.name(values+"_dequantized");
  auto node=operation("DequantizeLinear",build.name(dq+"_DQ"),{values,scale,point},dq);
  integer_attribute(node,"axis",weight.axis);
  auto& placement=placements[*index.unique_position(weight.node)];
  placement.before.push_back(std::move(node));
  placement.bindings.emplace_back(1,std::move(dq));
  replaced.insert(input);
 }
 auto* nodes=graph.mutable_node();
 google::protobuf::RepeatedPtrField<Node> merged;
 for(int position=0;position<nodes->size();++position) {
  auto* node=nodes->Mutable(position);
  if(auto it=placements.find(position);it!=placements.end()) {
   for(auto& before:it->second.before) merged.Add()->Swap(&before);
   for(auto& [slot,binding]:it->second.bindings) node->set_input(slot,std::move(binding));
  }
  merged.Add()->Swap(node);
 }
 nodes->Swap(&merged);
 drop_unread_initializers(graph,std::move(replaced));
}
}
MixedGraph prepare_mixed_graph(const AdmittedGraph& source,CalibrationReader& reader,int device,cudaStream_t stream,std::stop_token stop,const CalibrationProgress& progress) {
 const auto& admitted=source.input();
 const auto& selection=reader.input();
 if(admitted.task!=selection.task || admitted.graph_batch!=selection.graph_batch || admitted.width!=selection.width || admitted.height!=selection.height || admitted.channels!=selection.channels ||
    !admitted.calibration || !selection.calibration || admitted.calibration->source!=selection.calibration->source ||
    admitted.calibration->image_limit!=selection.calibration->image_limit || std::filesystem::absolute(admitted.calibration->path)!=selection.calibration->path)
  throw std::invalid_argument("calibration reader differs from the admitted deployment input");
 source.require_sources_unchanged();
 check_calibration_stop(stop);
 MixedGraph result;
 std::vector<Norm> norms;
 std::vector<MlpBias> biases;
 auto plan=[&]{
  auto calibration=source.source();
  prepare_calibration_graph(calibration,admitted);
  check_calibration_stop(stop);
  auto planned=plan_int8(calibration);
  const bool detection=admitted.task==ModelTask::Detection;
  Probes probes{reader,device,stream,progress,stop};
  if(detection) {
   norms=smoothable(calibration,planned);
   result.statistics.smoothing=smoothing_scales(calibration,norms,probes);
   apply_smoothing(calibration,norms,result.statistics.smoothing,stop);
  }
  const Index index(calibration.graph());
  std::map<std::string,std::int64_t> scalar;
  for(const auto& s:planned.activations()) {
   if(index.require_input(s.node,s.slot)!=s.tensor) throw std::invalid_argument("calibration activation identity changed: "+s.node);
   scalar.emplace(s.tensor,0);
  }
  for(auto& [name,value]:probes.maxima(calibration,scalar,CalibrationPass::Ranges)) {
   (void)activation_step(value.front());
   result.statistics.ranges.emplace(name,value.front());
  }
  if(detection) {
   biases=mlp_biases(calibration,planned);
   result.statistics.bias_shifts=bias_shifts(calibration,biases,result.statistics.ranges,probes);
  }
  return planned;
 }();
 check_calibration_stop(stop);
 result.model=source.source();
 prepare_deployment_graph(result.model,admitted,DeploymentPrecision::MixedInt8Float16);
 apply_smoothing(result.model,norms,result.statistics.smoothing,stop);
 apply_biases(result.model,biases,result.statistics.bias_shifts);
 insert_qdq(result.model,plan,result.statistics.ranges,stop);
 mmltk_onnx::checker::check_model(result.model);
 check_calibration_stop(stop);
 infer_shapes(result.model);
 verify_prepared_graph(source,result.model);
 check_calibration_stop(stop);
 reader.require_sources_unchanged();
 source.require_sources_unchanged();
 return result;
}
}
