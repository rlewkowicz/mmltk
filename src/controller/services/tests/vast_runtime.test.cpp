#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <nlohmann/json.hpp>
#include "controller/services/vast/vast_client.h"
#include "test_support/filesystem_test_utils.hpp"

namespace {
using namespace mmltk::controller::services;
using namespace mmltk::controller::contracts;

std::string sample_payload() {
  return R"json([
        {"id": 1001, "gpu_name": "H100 SXM", "num_gpus": 8, "dlperf_usd": 18.0, "dlperf": 120.0, "dph": 8.0, "reliability": 0.99},
        {"id": 1002, "gpu_name": "H100 PCIe", "num_gpus": 4, "dlperf_usd": 17.0, "dlperf": 90.0, "dph": 5.5, "reliability": 0.98},
        {"id": 1003, "gpu_name": "L40S", "num_gpus": 4, "dlperf_usd": 19.0, "dlperf": 70.0, "dph": 4.0, "reliability": 0.97},
        {"id": 1004, "gpu_name": "A100", "num_gpus": 2, "dlperf_usd": 30.0, "dlperf": 80.0, "dph": 3.0, "reliability": 0.95},
        {"id": 1005, "gpu_name": "B200", "num_gpus": 8, "dlperf_usd": 16.5, "dlperf": 140.0, "dph": 9.0, "reliability": 0.995}
    ])json";
}

TEST_CASE("Vast bridge records decode aliases and default absent or mistyped fields",
          "[gui][vast_runtime]") {
  const auto offers = parse_vast_offer_payload(
      R"([{"id":14.6,"offer_id":88,"num_gpus":3.5,"gpu_name":1,"dph":"1"}])");
  REQUIRE(offers.size() == 1U);
  CHECK(offers.front().offer_id == 15);
  CHECK(offers.front().num_gpus == 4);
  CHECK(offers.front().gpu_name.empty());
  CHECK(offers.front().dph == 0.0);
  CHECK(offers.front().reliability == 0.0);
  const auto instance = parse_vast_instance_payload(
      R"({"id":2,"cur_state":"running","current_state":"other","status_msg":"online","duration":2.75,"actual_status":0,"ports":{},"num_gpus":"4","machine_id":3.7})");
  CHECK(instance.instance_id == 2);
  CHECK(instance.machine_id == 4);
  CHECK(instance.current_state == "running");
  CHECK(instance.status_message == "online");
  CHECK(instance.duration_seconds == 2.75);
  CHECK(instance.actual_status.empty());
  CHECK(instance.ports.empty());
  CHECK(instance.num_gpus == 0);
  CHECK(instance.ssh_port == 0);
  const auto inventory = parse_vast_instances_payload(
      R"({"instances":[{"id":"1"},{"id":-1},{"instance_id":2},{"id":3}]})");
  REQUIRE(inventory.size() == 1U);
  CHECK(inventory.front().instance_id == 3);
  const auto created = parse_vast_create_instance_payload(
      R"({"success":true,"new_contract":5.5,"ask_id":9.2,"instance_api_key":false})");
  CHECK(created.offer_id == 9);
  CHECK(created.instance_id == 6);
  CHECK(created.instance_api_key.empty());
  CHECK_THROWS_WITH(parse_vast_create_instance_payload(R"({"success":1,"msg":"denied"})"),
                    "denied");
  CHECK_THROWS_WITH(parse_vast_create_instance_payload(R"({"success":true,"instance_id":6})"),
                    "Vast create-instance payload is missing `new_contract`");
}

TEST_CASE("test_parse_payload", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(sample_payload());
  REQUIRE((offers.size() == 5U));
  REQUIRE((offers[0].offer_id == 1001));
  REQUIRE((offers[2].gpu_name == "L40S"));
  CHECK(parse_vast_launch_template(" \t\n").template_hash.empty());
  CHECK(parse_vast_launch_template(" \r token-123\t ").template_hash == "token-123");
  CHECK(parse_vast_launch_template(R"({"bid_price":3.5})").bid_price == 3.5);
  CHECK(parse_vast_launch_template(R"({"price":2,"bid_price":1})").bid_price == 2.0);
  CHECK(parse_vast_launch_template(R"({"price":1,"price":4})").bid_price == 4.0);
  CHECK_THROWS_WITH(parse_vast_launch_template("{"), "Vast launch template is not valid JSON");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"unknown":true})"),
                    "unsupported Vast launch template field: unknown");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"price":false})"),
                    "Vast launch template `price` must be numeric");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"price":1,"bid_price":null})"),
                    "Vast launch template `bid_price` must be numeric");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"disk":"1"})"),
                    "Vast launch template `disk` must be numeric");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"label":1})"),
                    "Vast launch template `label` must be a string");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"ssh":1})"),
                    "Vast launch template `ssh` must be a boolean");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"args":"run"})"),
                    "Vast launch template `args` must be an array");
  CHECK_THROWS_WITH(parse_vast_launch_template(R"({"disk":false,"args":["run",0]})"),
                    "Vast launch template `args[]` entries must be strings");
  mmltk::testsupport::ScopedTempDir directory{"mmltk-vast-bridge"};
  const VastBridgeConfig config{.python_executable = MMLTK_VAST_BRIDGE_FIXTURE,
                                .bridge_script_path = directory / "request.argv",
                                .api_key = "fixture"};
  const auto create_arguments = [&](const VastLaunchTemplateOptions& options) {
    const auto result = create_vast_instance(config, 17, "test/image:tag", options);
    REQUIRE(result.success);
    CHECK(result.offer_id == 17);
    CHECK(result.instance_id == 23);
    return nlohmann::json::parse(mmltk::testsupport::read_text_file(config.bridge_script_path))
        .get<std::vector<std::string>>();
  };
  const auto options = parse_vast_launch_template(R"json({
  "price":1.25, "disk":0, "user":"tester", "login":"login value", "label":"launch-17",
  "onstart":"setup script", "onstart_cmd":"run command", "entrypoint":"entry", "ssh":true, "jupyter":true,
  "direct":true, "jupyter_dir":"/work dir", "jupyter_lab":true, "lang_utf8":true, "python_utf8":true,
  "extra":"extra value", "env":"NAME=some value", "args":["train", "", "two words", "--literal"],
  "force":true, "cancel_unavail":true, "template_hash":"hash"
 })json");
  const std::vector<std::string> expected{"create-instance",
                                          "17",
                                          "--image",
                                          "test/image:tag",
                                          "--bid-price",
                                          std::to_string(1.25),
                                          "--disk",
                                          std::to_string(0.0),
                                          "--user",
                                          "tester",
                                          "--login",
                                          "login value",
                                          "--label",
                                          "launch-17",
                                          "--onstart",
                                          "setup script",
                                          "--onstart-cmd",
                                          "run command",
                                          "--entrypoint",
                                          "entry",
                                          "--ssh",
                                          "--jupyter",
                                          "--direct",
                                          "--jupyter-dir",
                                          "/work dir",
                                          "--jupyter-lab",
                                          "--lang-utf8",
                                          "--python-utf8",
                                          "--extra",
                                          "extra value",
                                          "--env",
                                          "NAME=some value",
                                          "--force",
                                          "--cancel-unavail",
                                          "--template-hash",
                                          "hash",
                                          "--args",
                                          "train",
                                          "",
                                          "two words",
                                          "--literal"};
  CHECK(create_arguments(options) == expected);
  const auto omitted = parse_vast_launch_template(R"({"user":"","ssh":false,"args":[]})");
  CHECK(create_arguments(omitted) ==
        std::vector<std::string>{"create-instance", "17", "--image", "test/image:tag"});
}

TEST_CASE("test_parse_payload_from_object_rows", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(
      R"json({"rows":[{"id": 2001, "gpu_name": "L4", "num_gpus": 4, "dlperf_usd": 12.0}]})json");
  REQUIRE((offers.size() == 1U));
  REQUIRE((offers[0].offer_id == 2001));
}

TEST_CASE("test_rank_filters_and_limits", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(sample_payload());
  const std::vector<VastOfferSummary> ranked = rank_vast_offers(
      offers, {ProviderGpuFamily::H100, ProviderGpuFamily::LSeries, ProviderGpuFamily::B200}, 2, 4);
  REQUIRE((ranked.size() == 2U));
  REQUIRE((ranked[0].offer_id == 1003));
  REQUIRE((ranked[1].offer_id == 1001));
}

TEST_CASE("test_rank_excludes_under_min_gpu_count", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(sample_payload());
  const std::vector<VastOfferSummary> ranked =
      rank_vast_offers(offers, {ProviderGpuFamily::A100, ProviderGpuFamily::H100}, 4, 4);
  REQUIRE((ranked.size() == 2U));
  for (const VastOfferSummary& offer : ranked) {
    REQUIRE((offer.num_gpus >= 4));
  }
}

TEST_CASE("test_l_series_matches_l4_family", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(
      R"json([{"id": 3001, "gpu_name": "L4", "num_gpus": 4, "dlperf_usd": 15.0, "dlperf": 50.0, "dph": 3.0, "reliability": 0.96}])json");
  const std::vector<VastOfferSummary> ranked =
      rank_vast_offers(offers, {ProviderGpuFamily::LSeries}, 2, 4);
  REQUIRE((ranked.size() == 1U));
  REQUIRE((ranked[0].family == ProviderGpuFamily::LSeries));
}

TEST_CASE("test_rank_tie_breakers_prefer_lower_price_then_reliability", "[gui][vast_runtime]") {
  const std::vector<VastRawOffer> offers = parse_vast_offer_payload(
      R"json([
            {"id": 4001, "gpu_name": "H200", "num_gpus": 4, "dlperf_usd": 20.0, "dlperf": 100.0, "dph": 5.0, "reliability": 0.95},
            {"id": 4002, "gpu_name": "H200", "num_gpus": 4, "dlperf_usd": 20.0, "dlperf": 100.0, "dph": 4.5, "reliability": 0.94},
            {"id": 4003, "gpu_name": "H200", "num_gpus": 4, "dlperf_usd": 20.0, "dlperf": 100.0, "dph": 4.5, "reliability": 0.97}
        ])json");
  const std::vector<VastOfferSummary> ranked =
      rank_vast_offers(offers, {ProviderGpuFamily::H200}, 3, 4);
  REQUIRE((ranked.size() == 3U));
  REQUIRE((ranked[0].offer_id == 4003));
  REQUIRE((ranked[1].offer_id == 4002));
  REQUIRE((ranked[2].offer_id == 4001));
}
}  // namespace
