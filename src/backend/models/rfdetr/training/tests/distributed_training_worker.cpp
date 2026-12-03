#include "training_gradient_fixture.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include <chrono>
#include <array>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <fstream>
#include <iterator>
#include "src/backend/models/rfdetr/training/train.h"
int main(int argc, char** argv) {
 using namespace mmltk::backend::models::rfdetr;
 DistributedContext group;
 int rank = -1;
 try {
  if (argc != 5) throw std::invalid_argument("distributed training helper requires store, rank, selected device ordinal, case");
  rank = std::stoi(argv[2]);
  const int device = std::stoi(argv[3]);
  mmltk::backend::ml::cuda::TorchCudaDeviceGuard guard(mmltk::backend::ml::cuda::checked_device_index(device));
  if (std::string_view(argv[4]) == "scratch-run") {
   std::ifstream file(std::string(argv[1]) + ".request.json");
   const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
   auto request = decode_train_request_json(text);
   request.device_id = device;
   request.device_ids.clear();
   request.distributed_worker = true;
   request.distributed_rank = rank;
   request.distributed_world_size = 2;
   request.distributed_store_path = argv[1];
   (void)run_training(request);
   return 0;
  }
  group = make_distributed_context(argv[1], rank, 2, device, std::chrono::seconds(45));
  agree_training_topology(group, device);
  const auto precision = agree_training_precision(group, device, mmltk::backend::models::rfdetr::ComputePrecision::Float16, true);
  const std::array<std::uint8_t, 2> precision_signature{static_cast<std::uint8_t>(precision.autocast_dtype), static_cast<std::uint8_t>(precision.fused_optimizer)};
  distributed_agree(group, "precision", precision_signature);
  const std::array<std::uint8_t, 3> signature{3, 2, 1};
  distributed_agree(group, "fixture", signature);
  if (std::string_view(argv[4]) == "cancel") {
   auto ready = torch::ones({1}, torch::TensorOptions().device(mmltk::backend::ml::cuda::cuda_device(device)).dtype(torch::kInt32));
   distributed_all_reduce_tensor(group, ready);
   mmltk::backend::ml::cuda::getCurrentCUDAStream(mmltk::backend::ml::cuda::checked_device_index(device)).synchronize();
   if (group.rank == 0) throw std::runtime_error("injected training cancellation");
   // The peer's first failure aborts the communicator while this rank is
   // waiting on the next real collective. It must leave with a fatal result.
   distributed_all_reduce_tensor(group, ready);
   mmltk::backend::ml::cuda::getCurrentCUDAStream(mmltk::backend::ml::cuda::checked_device_index(device)).synchronize();
   throw std::runtime_error("cancelled peer unexpectedly completed its collective");
  }
  if (std::string_view(argv[4]).starts_with("cancel-")) testsupport::exercise_collective_cancellation(group, device, std::string_view(argv[4]).substr(7));
  if (std::string_view(argv[4]) == "early-failure") testsupport::exercise_early_bucket_overlap(group, device, true);
  if (std::string_view(argv[4]).starts_with("family-")) {
   testsupport::exercise_prepared_training(group, device, std::string_view(argv[4]).substr(7));
   distributed_shutdown(group);
   return 0;
  }
  testsupport::exercise_training_initialization(group, device);
  testsupport::exercise_early_bucket_overlap(group, device);
  testsupport::exercise_gradient_trajectory(group, device);
  testsupport::exercise_target_count_handoff(group, device);
  testsupport::exercise_prepared_training(group, device);
  testsupport::exercise_prepared_training(group, device, {}, true);
  distributed_shutdown(group);
  return 0;
 } catch (const std::exception& error) {
  std::fprintf(stderr, "distributed training rank %d failed: %s\n", rank, error.what());
  distributed_abort(group);
  return 1;
 }
}
