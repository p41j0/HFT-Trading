// libFuzzer harness: FIX frame extraction/parse + wire parsers + fixed-point
// string parsing (roadmap #25). Build with -DHFT_ENABLE_FUZZ=ON (Clang).
#include "hft/ea_executor.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace hft;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string s(reinterpret_cast<const char*>(data), size);

    FixCodec codec;
    std::vector<std::string> frames;
    codec.extract_frames(s.data(), s.size(), frames);
    FixMarketDataParser parser;
    const std::size_t cap = frames.size() < 32 ? frames.size() : 32;
    for (std::size_t i = 0; i < cap; ++i)
        parser.parse(frames[i].data(), frames[i].size(), 1);

    if (size > 0) {
        (void)parse_px(s.data(), size);
        Lots lots = 0;
        (void)parse_lots(s.data(), size, lots);
    }

    ExecutionReport rep{};
    (void)parse_ea_report(s, rep);
    TerminalTicket tk{};
    std::string sym;
    (void)parse_ea_position(s, tk, sym);
    TerminalSnapshot snap{};
    (void)parse_ea_audit_end(s, snap);
    return 0;
}