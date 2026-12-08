#include "wasapi_pcm.h"

#include <iostream>
#include <sstream>
#include <string>

int main()
{
    using ace68k::WasapiPcm;
    constexpr auto packetFrames = 441;
    const std::string first(packetFrames * WasapiPcm::frameBytes, 'a');
    const std::string last(packetFrames * WasapiPcm::frameBytes, 'b');
    const std::string silence(packetFrames * WasapiPcm::frameBytes, '\0');
    constexpr auto start = 90000000ULL;
    constexpr auto packetTime = 100000ULL;

    std::ostringstream pcm;
    WasapiPcm timeline(pcm);
    timeline.append(first.data(), packetFrames, start);
    timeline.append(last.data(), packetFrames, start + 2 * packetTime);
    if (pcm.str() != first + silence + last || timeline.frames() != 3 * packetFrames) {
        std::cerr << "A missing 10 ms packet must leave 441 silent frames\n";
        return 1;
    }

    std::ostringstream withTimestampError;
    WasapiPcm uncertain(withTimestampError);
    uncertain.append(first.data(), packetFrames, start);
    uncertain.append(first.data(), packetFrames, std::nullopt);
    uncertain.append(nullptr, packetFrames, start + 3 * packetTime);
    uncertain.append(last.data(), packetFrames, start + 4 * packetTime);
    if (withTimestampError.str() != first + first + silence + silence + last) {
        std::cerr << "Count samples with an invalid timestamp and keep silent packets\n";
        return 1;
    }
}
