// S3 strategy instance / tab runtime: offline tests for lifecycle, presets,
// cloning, file safety and per-instance accounting.
#include "hft/hold_policy.hpp"
#include "hft/strategy_instance.hpp"
#include "hft/ui_bridge_v3.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace hft;

namespace {

int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

bool has_text(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

InstancePreset base_preset() {
    InstancePreset p;
    p.instance = "EURUSD/A";
    p.strategy = "momentum";
    p.symbol = "EURUSD";
    p.group = "A";
    p.scheduler = "global";
    p.state = "running";
    p.fast_venue = 1;
    p.slow_venue = 2;
    p.legb_venue = 3;
    p.trade_venue = 2;
    p.fast_venues = {1, 4};
    p.signal_venues = {5};
    p.point_px = 1000;
    p.min_gap_points = 25;
    p.max_spread_points = 200;
    p.lot = 1;
    p.signal_mode = 1;
    p.commission_points = 0.1;
    p.window = 32;
    p.contract_size = 100000.0;
    return p;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // 1. Lifecycle transitions.
    {
        StrategyInstance inst(base_preset());
        CHECK(inst.state() == InstanceState::Stopped);
        CHECK(inst.name() == "EURUSD/A");
        CHECK(inst.strategy() == "momentum");
        CHECK(inst.scheduler() == "global");
        CHECK(!inst.pause(10));
        CHECK(!inst.resume(10));
        CHECK(!inst.stop(10));
        CHECK(inst.start(100));
        CHECK(inst.state() == InstanceState::Running);
        CHECK(inst.started_ns() == 100);
        CHECK(inst.state_since_ns() == 100);
        CHECK(!inst.start(200));
        CHECK(inst.pause(200));
        CHECK(inst.state() == InstanceState::Paused);
        CHECK(!inst.pause(300));
        CHECK(!inst.start(300));
        CHECK(inst.resume(400));
        CHECK(inst.state() == InstanceState::Running);
        CHECK(!inst.resume(500));
        CHECK(inst.stop(600));
        CHECK(inst.state() == InstanceState::Stopped);
        CHECK(inst.started_ns() == 0);
        CHECK(inst.start(700));
        CHECK(inst.started_ns() == 700);
    }

    // 2. Enum names and parser.
    {
        CHECK(std::string(instance_state_name(InstanceState::Stopped)) ==
              "stopped");
        CHECK(std::string(instance_state_name(InstanceState::Running)) ==
              "running");
        CHECK(std::string(instance_state_name(InstanceState::Paused)) ==
              "paused");
        InstanceState s = InstanceState::Running;
        CHECK(parse_instance_state(" stopped ", s));
        CHECK(s == InstanceState::Stopped);
        CHECK(parse_instance_state("PAUSED", s));
        CHECK(s == InstanceState::Paused);
        CHECK(!parse_instance_state("pausedx", s));
        CHECK(!parse_instance_state("", s));
    }

    // 3. JSON round trip preserves every field.
    {
        InstancePreset p = base_preset();
        p.strategy = "leadlag";
        p.group = "B";
        p.instance = "EURUSD/B";
        p.trade_venue = 3;
        p.fast_venues = {1, 4, 6};
        p.signal_venues = {5, 7};
        p.min_gap_points = 37;
        p.max_spread_points = 211;
        p.lot = 23;
        p.exit_dev_points = 9;
        p.exit_mode = "combined_gap";
        p.combined_target_points = 44;
        p.leg_tp_points = 4100;
        p.leg_sl_points = 4200;
        p.pair_tp_money = 12.5;
        p.pair_sl_money = 3.25;
        p.signal_mode = 0;
        p.commission_points = 1.75;
        p.window = 64;
        p.confirm_ticks = 5;
        p.persist_prints = 4;
        p.persist_window_ms = 300;
        p.quote_max_age_ms = 200;
        p.slippage_buffer_points = 2.5;
        p.lead_decay_points = 7.5;
        p.band_points = 18;
        p.min_div_points = 6;
        p.imbalance_threshold = 0.7;
        p.contract_size = 1.0;
        p.microprice = true;
        p.model_path = "models/test_linear.json";
        p.state = "paused";

        std::string error;
        InstancePreset q;
        CHECK(InstancePreset::parse_json(p.to_json(), q, &error));
        CHECK(error.empty());
        CHECK(q.schema == InstancePreset::kSchema);
        CHECK(q.instance == p.instance);
        CHECK(q.strategy == p.strategy);
        CHECK(q.symbol == p.symbol);
        CHECK(q.group == p.group);
        CHECK(q.scheduler == p.scheduler);
        CHECK(q.state == "paused");
        CHECK(q.fast_venue == p.fast_venue);
        CHECK(q.slow_venue == p.slow_venue);
        CHECK(q.legb_venue == p.legb_venue);
        CHECK(q.trade_venue == p.trade_venue);
        CHECK(q.fast_venues == p.fast_venues);
        CHECK(q.signal_venues == p.signal_venues);
        CHECK(q.point_px == p.point_px);
        CHECK(q.min_gap_points == p.min_gap_points);
        CHECK(q.max_spread_points == p.max_spread_points);
        CHECK(q.lot == p.lot);
        CHECK(q.exit_dev_points == p.exit_dev_points);
        CHECK(q.exit_mode == p.exit_mode);
        CHECK(q.combined_target_points == p.combined_target_points);
        CHECK(q.leg_tp_points == p.leg_tp_points);
        CHECK(q.leg_sl_points == p.leg_sl_points);
        CHECK(q.pair_tp_money == p.pair_tp_money);
        CHECK(q.pair_sl_money == p.pair_sl_money);
        CHECK(q.signal_mode == p.signal_mode);
        CHECK(q.commission_points == p.commission_points);
        CHECK(q.window == p.window);
        CHECK(q.confirm_ticks == p.confirm_ticks);
        CHECK(q.persist_prints == p.persist_prints);
        CHECK(q.persist_window_ms == p.persist_window_ms);
        CHECK(q.quote_max_age_ms == p.quote_max_age_ms);
        CHECK(q.slippage_buffer_points == p.slippage_buffer_points);
        CHECK(q.lead_decay_points == p.lead_decay_points);
        CHECK(q.band_points == p.band_points);
        CHECK(q.min_div_points == p.min_div_points);
        CHECK(q.imbalance_threshold == p.imbalance_threshold);
        CHECK(q.contract_size == p.contract_size);
        CHECK(q.microprice == p.microprice);
        CHECK(q.model_path == p.model_path);
        CHECK(p.to_json() == q.to_json());
    }

    // 4. Parser rejects malformed, unknown and credential-like fields.
    {
        InstancePreset p;
        std::string error;
        CHECK(!InstancePreset::parse_json("{", p, &error));
        CHECK(!error.empty());
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A/B\"}", p, &error));
        CHECK(has_text(error, "strategy"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A/B\",\"strategy\":\"momentum\","
            "\"symbol\":\"EURUSD\",\"trade_venue\":2,\"password\":\"x\"}",
            p, &error));
        CHECK(has_text(error, "credential-like"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A/B\",\"strategy\":\"momentum\","
            "\"symbol\":\"EURUSD\",\"trade_venue\":2,\"passphrase\":\"x\"}",
            p, &error));
        CHECK(has_text(error, "credential-like"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A/B\",\"strategy\":\"momentum\","
            "\"symbol\":\"EURUSD\",\"trade_venue\":2,\"comment\":\"x\"}",
            p, &error));
        CHECK(has_text(error, "unknown preset field"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"schema\":1,\"instance\":\"A/B\","
            "\"strategy\":\"momentum\",\"symbol\":\"EURUSD\","
            "\"trade_venue\":2}", p, &error));
        CHECK(has_text(error, "duplicate"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A/B\",\"strategy\":\"momentum\","
            "\"symbol\":\"EURUSD\",\"trade_venue\":2} trailing",
            p, &error));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":\"bad\",\"instance\":\"A/B\","
            "\"strategy\":\"momentum\",\"symbol\":\"EURUSD\","
            "\"trade_venue\":2}", p, &error));
        CHECK(has_text(error, "schema"));
        CHECK(!InstancePreset::parse_json(
            "{\"schema\":1,\"instance\":\"A\\u00e9\","
            "\"strategy\":\"momentum\",\"symbol\":\"EURUSD\","
            "\"trade_venue\":2}", p, &error));
        CHECK(has_text(error, "escape"));
    }

    // 5. Validation is fail-closed at every boundary.
    {
        std::string error;
        InstancePreset p = base_preset();
        CHECK(p.validate(&error));

        p = base_preset();
        p.schema = 2;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "schema"));

        p = base_preset();
        p.instance.clear();
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "instance"));

        p = base_preset();
        p.instance = "A/B/C";
        error.clear();
        CHECK(!p.validate(&error));

        p = base_preset();
        p.instance = "../A";
        error.clear();
        CHECK(!p.validate(&error));

        p = base_preset();
        p.strategy = "bogus";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "strategy"));

        p = base_preset();
        p.symbol.clear();
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "symbol"));

        p = base_preset();
        p.scheduler = "desk";
        error.clear();
        CHECK(p.validate(&error));
        CHECK(p.scheduler == "desk");

        p = base_preset();
        p.scheduler = "bad name";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "scheduler"));

        p = base_preset();
        p.scheduler.clear();
        CHECK(p.validate(&error));
        CHECK(p.scheduler == "global");

        p = base_preset();
        p.state = "runningx";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "state"));

        p = base_preset();
        p.trade_venue = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "trade_venue"));

        p = base_preset();
        p.fast_venue = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "fast_venue"));

        p = base_preset();
        p.fast_venues = {1, 1};
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "venue reference"));

        p = base_preset();
        p.point_px = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "point_px"));

        p = base_preset();
        p.min_gap_points = -1;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "min_gap_points"));

        p = base_preset();
        p.lot = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "lot"));

        p = base_preset();
        p.exit_mode = "manual";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "exit_mode"));

        p = base_preset();
        p.signal_mode = 2;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "signal_mode"));

        p = base_preset();
        p.commission_points = -1.0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "commission_points"));

        p = base_preset();
        p.window = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "window"));

        p = base_preset();
        p.imbalance_threshold = 1.5;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "imbalance_threshold"));

        p = base_preset();
        p.contract_size = 0.0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "contract_size"));

        p = base_preset();
        p.model_path = "models/../secret.json";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "model_path"));

        p = base_preset();
        p.model_path = "/abs/model.json";
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "model_path"));

        p = base_preset();
        p.strategy = "ml_alpha";
        p.model_path.clear();
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "model_path"));

        p = base_preset();
        p.strategy = "twoleg";
        p.slow_venue = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "slow_venue"));

        p = base_preset();
        p.strategy = "twoleg";
        p.slow_venue = 2;
        p.legb_venue = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "legb_venue"));

        p = base_preset();
        p.strategy = "hidden";
        p.legb_venue = 0;
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "hedge venue"));

        p = base_preset();
        p.state.clear();
        error.clear();
        CHECK(!p.validate(&error));
        CHECK(has_text(error, "state"));
    }

    // 6. Rebuild support separates self-contained strategies from pair state.
    {
        InstancePreset p = base_preset();
        CHECK(p.can_rebuild_live());
        for (const char* kind : {"meanrev", "leadlag", "leadlag_persistence",
                                 "rangefade", "microrev", "vwaprev",
                                 "imbalance"}) {
            p.strategy = kind;
            CHECK(p.can_rebuild_live());
        }
        p.strategy = "twoleg";
        CHECK(!p.can_rebuild_live());
        p.strategy = "hidden";
        CHECK(!p.can_rebuild_live());
    }

    // 7. Registry: stable handles, duplicate rejection, clone isolation.
    {
        StrategyInstanceRegistry reg;
        std::string error;
        InstancePreset p = base_preset();
        StrategyInstance* a = reg.add(p, 1000, &error);
        CHECK(a != nullptr);
        CHECK(a->state() == InstanceState::Stopped);
        CHECK(a->state_since_ns() == 1000);
        CHECK(reg.size() == 1);
        CHECK(reg.find("EURUSD/A") == a);
        CHECK(reg.find("EURUSD/Z") == nullptr);

        CHECK(reg.add(p, 2000, &error) == nullptr);
        CHECK(has_text(error, "already exists"));
        CHECK(reg.size() == 1);

        InstanceStats st;
        st.signals = 7;
        st.orders = 3;
        st.fills = 2;
        st.closes = 1;
        st.realized_points = 4.5;
        st.floating_points = -1.5;
        st.realized_currency = 9.25;
        st.floating_currency = -2.5;
        st.mark_px = 1.0845;
        a->set_stats(st);
        a->start(3000);
        a->set_preset_path("state/presets/EURUSD_A.preset");
        CHECK(a->stats().pnl_points() == 3.0);
        CHECK(a->stats().pnl_currency() == 6.75);
        CHECK(reg.count_state(InstanceState::Running) == 1);

        StrategyInstance* b = reg.clone("EURUSD/A", "EURUSD/C", 4000,
                                        &error);
        CHECK(b != nullptr);
        CHECK(b->name() == "EURUSD/C");
        CHECK(b->preset().group == "C");
        CHECK(b->state() == InstanceState::Stopped);
        CHECK(b->state_since_ns() == 4000);
        CHECK(b->stats().signals == 0);
        CHECK(b->preset_path().empty());
        CHECK(b->preset().min_gap_points == 25);
        CHECK(reg.size() == 2);
        CHECK(reg.count_state(InstanceState::Stopped) == 1);

        b->preset_mut().min_gap_points = 31;
        CHECK(reg.find("EURUSD/A")->preset().min_gap_points == 25);
        CHECK(reg.find("EURUSD/C")->preset().min_gap_points == 31);

        error.clear();
        CHECK(reg.clone("missing", "EURUSD/D", 5000, &error) == nullptr);
        CHECK(has_text(error, "unknown instance"));
        error.clear();
        CHECK(reg.clone("EURUSD/A", "EURUSD/C", 5000, &error) == nullptr);
        CHECK(has_text(error, "already exists"));
        error.clear();
        CHECK(reg.clone("EURUSD/A", "bad name", 5000, &error) == nullptr);
        CHECK(!error.empty());

        InstancePreset bad = base_preset();
        bad.trade_venue = 0;
        error.clear();
        CHECK(reg.add(bad, 6000, &error) == nullptr);
        CHECK(has_text(error, "trade_venue"));
        CHECK(reg.size() == 2);

        CHECK(!reg.remove("missing"));
        CHECK(reg.remove("EURUSD/C"));
        CHECK(reg.size() == 1);
        CHECK(reg.find("EURUSD/C") == nullptr);
        CHECK(reg.find("EURUSD/A") != nullptr);
    }

    // 8. Preset naming never escapes the preset directory.
    {
        CHECK(instance_name_valid("EURUSD/A"));
        CHECK(instance_name_valid("EURUSD/A-2"));
        CHECK(instance_name_valid("XAUUSDs/B_clone.1"));
        CHECK(!instance_name_valid(""));
        CHECK(!instance_name_valid("/A"));
        CHECK(!instance_name_valid("A/"));
        CHECK(!instance_name_valid("A//B"));
        CHECK(!instance_name_valid("A/B/C"));
        CHECK(!instance_name_valid("../A"));
        CHECK(!instance_name_valid("A/../B"));
        CHECK(!instance_name_valid("A B"));
        CHECK(!instance_name_valid("A\\B"));
        CHECK(!instance_name_valid(std::string(48, 'A')));

        CHECK(instance_preset_filename("EURUSD/A") == "EURUSD_A.preset");
        CHECK(instance_preset_filename("XAUUSDs/B-2") ==
              "XAUUSDs_B-2.preset");
        CHECK(instance_preset_filename("../x") == "_.._x.preset");
        CHECK(instance_preset_filename("") == "instance.preset");
        const std::string joined = instance_preset_path("state/presets",
                                                        "EURUSD/A");
        CHECK(joined.find("state") != std::string::npos);
        CHECK(joined.find("EURUSD_A.preset") != std::string::npos);
        CHECK(joined.find("..") == std::string::npos);
        CHECK(instance_preset_path("", "EURUSD/A") == "EURUSD_A.preset");
    }

    // 9. File save/load is validated and never leaves partial JSON.
    {
        const auto dir = std::filesystem::temp_directory_path() /
                         "hft_s3_instance_test";
        std::error_code cleanup;
        std::filesystem::remove_all(dir, cleanup);
        std::filesystem::create_directories(dir, cleanup);
        const std::string path = (dir / "EURUSD_A.preset").string();
        const std::string temp = path + ".tmp";

        InstancePreset p = base_preset();
        p.state = "running";
        p.microprice = true;
        std::string error;
        CHECK(p.save_file(path, &error));
        CHECK(error.empty());
        CHECK(std::filesystem::exists(path));
        CHECK(!std::filesystem::exists(temp));

        InstancePreset q;
        CHECK(q.load_file(path, &error));
        CHECK(error.empty());
        CHECK(q.to_json() == p.to_json());
        CHECK(q.microprice);
        CHECK(q.state == "running");

        p.min_gap_points = 99;
        p.state = "paused";
        CHECK(p.save_file(path, &error));
        InstancePreset r;
        CHECK(r.load_file(path, &error));
        CHECK(r.min_gap_points == 99);
        CHECK(r.state == "paused");

        InstancePreset bad = base_preset();
        bad.trade_venue = 0;
        const std::string before = r.to_json();
        CHECK(!bad.save_file(path, &error));
        InstancePreset after;
        CHECK(after.load_file(path, &error));
        CHECK(after.to_json() == before);

        const auto write_raw = [&](const std::string& name,
                                   const std::string& body) {
            const std::string p2 = (dir / name).string();
            std::ofstream out(p2, std::ios::binary | std::ios::trunc);
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
            return p2;
        };
        const std::string secret =
            write_raw("secret.preset",
                      "{\"schema\":1,\"instance\":\"EURUSD/A\","
                      "\"strategy\":\"momentum\",\"symbol\":\"EURUSD\","
                      "\"trade_venue\":2,\"api_key\":\"x\"}");
        error.clear();
        InstancePreset z;
        CHECK(!z.load_file(secret, &error));
        CHECK(has_text(error, "credential-like"));

        const std::string big = write_raw("big.preset",
                                          std::string(70000, 'x'));
        CHECK(!z.load_file(big, &error));
        CHECK(has_text(error, "64 KiB"));

        const std::string empty = write_raw("empty.preset", "");
        CHECK(!z.load_file(empty, &error));
        CHECK(has_text(error, "empty"));

        const std::string bom =
            write_raw("bom.preset", "\xEF\xBB\xBF" + base_preset().to_json());
        CHECK(z.load_file(bom, &error));
        CHECK(z.instance == base_preset().instance);

        const std::string no_file = (dir / "missing.preset").string();
        CHECK(!z.load_file(no_file, &error));
        CHECK(!z.load_file("", &error));

        std::filesystem::remove_all(dir, cleanup);
    }

#ifdef _WIN32
    // 10. Additive v3 bridge: snapshot, commands, truncation, absence.
    {
        const char* ns = "s3_strategy_instance_bridge_test";
        UiInstancePublisherV3 pub(ns);
        CHECK(pub.valid());
        UiInstanceControlsV3 ctl(ns);
        CHECK(ctl.valid());
        UiInstanceReaderV3 rd(ns);
        CHECK(rd.valid());

        UiInstanceBlobV3 blob{};
        blob.ts_ns = 123456;
        blob.ready = 1;
        blob.entries_enabled = 1;
        blob.account_equity = 1000.0;
        blob.session_profit_currency = 2.5;
        blob.instance_count = 2;
        blob.max_instances = 8;
        std::snprintf(blob.instances[0].name,
                      sizeof(blob.instances[0].name), "%s", "EURUSD/A");
        std::snprintf(blob.instances[0].symbol,
                      sizeof(blob.instances[0].symbol), "%s", "EURUSD");
        std::snprintf(blob.instances[0].strategy,
                      sizeof(blob.instances[0].strategy), "%s", "momentum");
        std::snprintf(blob.instances[0].scheduler,
                      sizeof(blob.instances[0].scheduler), "%s", "global");
        std::snprintf(blob.instances[0].preset,
                      sizeof(blob.instances[0].preset), "%s",
                      "state/presets/EURUSD_A.preset");
        blob.instances[0].state = UiInstanceStateRunningV3;
        blob.instances[0].state_since_ns = 100;
        blob.instances[0].signals = 7;
        blob.instances[0].orders = 3;
        blob.instances[0].fills = 2;
        blob.instances[0].closes = 1;
        blob.instances[0].realized_points = 4.5;
        blob.instances[0].floating_points = -1.5;
        blob.instances[0].realized_currency = 9.25;
        blob.instances[0].floating_currency = -2.5;
        blob.instances[0].mark_px = 1.0845;
        blob.instances[0].trade_venue = 2;
        blob.instances[0].schedule_state = 1;
        blob.instances[0].schedule_next_ns = 999;
        std::snprintf(blob.instances[1].name,
                      sizeof(blob.instances[1].name), "%s", "EURUSD/C");
        blob.instances[1].state = UiInstanceStatePausedV3;
        blob.instances[1].signals = 0;

        UiInstanceBlobV3 none;
        CHECK(!rd.read_latest(none));
        pub.publish(blob);
        UiInstanceBlobV3 back;
        CHECK(rd.read_latest(back));
        CHECK(back.ts_ns == 123456);
        CHECK(back.instance_count == 2);
        CHECK(std::string(back.instances[0].name) == "EURUSD/A");
        CHECK(back.instances[0].state == UiInstanceStateRunningV3);
        CHECK(back.instances[0].signals == 7);
        CHECK(back.instances[0].realized_currency == 9.25);
        CHECK(back.instances[1].state == UiInstanceStatePausedV3);
        CHECK(back.instances[1].signals == 0);
        CHECK(back.instances[0].schedule_next_ns == 999);

        ctl.push_command(UiInstanceCmdStartV3, "EURUSD/A");
        ctl.push_command(UiInstanceCmdLoadPresetV3, "EURUSD/A",
                         "state/presets/EURUSD_A.preset");
        CHECK(ctl.command_write_idx() == 2);
        int seen = 0;
        pub.drain_commands([&](const UiInstanceCommandV3& cmd) {
            ++seen;
            if (seen == 1) {
                CHECK(cmd.kind == UiInstanceCmdStartV3);
                CHECK(std::string(cmd.instance) == "EURUSD/A");
            }
            if (seen == 2) {
                CHECK(cmd.kind == UiInstanceCmdLoadPresetV3);
                CHECK(std::string(cmd.arg) ==
                      "state/presets/EURUSD_A.preset");
            }
        });
        CHECK(seen == 2);

        char long_name[128];
        std::memset(long_name, 'A', sizeof(long_name));
        long_name[sizeof(long_name) - 1] = 0;
        ctl.push_command(UiInstanceCmdCloneV3, long_name, long_name);
        pub.drain_commands([&](const UiInstanceCommandV3& cmd) {
            ++seen;
            CHECK(cmd.kind == UiInstanceCmdCloneV3);
            CHECK(std::strlen(cmd.instance) ==
                  sizeof(cmd.instance) - 1);
            CHECK(std::strlen(cmd.arg) == sizeof(cmd.arg) - 1);
        });
        CHECK(seen == 3);

        UiInstanceReaderV3 absent("s3_absent_bridge");
        CHECK(!absent.valid());
        UiInstanceBlobV3 missing;
        CHECK(!absent.read_latest(missing));
    }
#else
    // 10. Headless builds expose the same bridge types as safe no-ops.
    // Lock that contract so a future Linux implementation cannot silently
    // claim a shared mapping that does not exist.
    {
        const char* ns = "s3_strategy_instance_bridge_test";
        UiInstancePublisherV3 pub(ns);
        UiInstanceControlsV3 ctl(ns);
        UiInstanceReaderV3 rd(ns);
        CHECK(!pub.valid());
        CHECK(!ctl.valid());
        CHECK(!rd.valid());
        ctl.push_command(UiInstanceCmdStartV3, "EURUSD/A");
        CHECK(ctl.command_write_idx() == 0);

        UiInstanceBlobV3 blob{};
        blob.ts_ns = 123456;
        blob.instance_count = 1;
        pub.publish(blob);
        int seen = 0;
        pub.drain_commands([&](const UiInstanceCommandV3&) { ++seen; });
        CHECK(seen == 0);

        UiInstanceBlobV3 back{};
        CHECK(!rd.read_latest(back));
    }
#endif

    // A1: stop-loss bypasses MinOrderTime / randomized closure; TP does not.
    {
        using hft::exit_gate_open;
        const std::int64_t now = 1000;      // ns
        const std::int64_t hold = 5000;     // deadline 4us later
        // SL inside the hold window exits when protection is on (default).
        CHECK(exit_gate_open(now, hold, /*is_sl=*/true, /*protect=*/true));
        // TP inside the hold window still waits.
        CHECK(!exit_gate_open(now, hold, /*is_sl=*/false, /*protect=*/true));
        // Legacy: SL also waits when protection is disabled.
        CHECK(!exit_gate_open(now, hold, /*is_sl=*/true, /*protect=*/false));
        // No active hold -> any exit is allowed.
        CHECK(exit_gate_open(now, /*hold=*/0, /*is_sl=*/false, true));
        // Deadline already passed -> TP allowed.
        CHECK(exit_gate_open(/*now=*/6000, hold, /*is_sl=*/false, true));
    }

    // A3: TP/SL anchor selection.
    {
        using hft::tp_sl_anchor_px;
        // entry anchor (default) uses the fill.
        CHECK(tp_sl_anchor_px(240005000, 239980000, false) == 240005000);
        // signal anchor uses the reference when present.
        CHECK(tp_sl_anchor_px(240005000, 239980000, true) == 239980000);
        // signal anchor without a reference falls back to the fill.
        CHECK(tp_sl_anchor_px(240005000, 0, true) == 240005000);
    }

    std::printf("s3 tests failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
