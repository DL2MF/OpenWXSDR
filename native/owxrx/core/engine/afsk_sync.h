#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "frame_sync.h"

namespace owx {

// iMet-1-RS / iMet-4 receive chain behind the FM discriminator (2.0.16.012).
//
// These sondes do not key the carrier with the data bits: the FM carrier is
// modulated with Bell-202 audio tones, 1200 Hz for a one (mark, also idle)
// and 2200 Hz for a zero (space), 1200 baud, asynchronous 8N1 bytes sent
// LSB first. There is no sync word, so a FrameSync cannot lock on it - the
// reason owxrx opened a channel on a 404.000 MHz iMet-4 and closed it again
// without a single frame.
//
// Stages, at the channel rate (~96 kHz) in:
//   1. low-pass and decimate the discriminator to ~24 kHz
//   2. sliding one-bit DFT at 1200 and 2200 Hz: soft bit = mark - space
//   3. UART: each byte re-synchronises on the falling edge of its start bit,
//      so the sonde's clock never drifts far; a byte whose stop bit is not a
//      mark is dropped
//   4. packet parser: SOH 0x01, packet id, fixed length (XDATA: length byte),
//      CRC-16/CCITT init 0x1D0F. Only CRC-good packets go further.
//   5. Packets close together form one burst (an iMet sends GPS + PTU once a
//      second); a burst ends after 0.4 s without a new packet and is handed
//      over as one CapturedFrame, the packets back to back.
class AfskSync {
public:
    using Sink = FrameSync::Sink;

    AfskSync(const Profile& profile, double sampleRate, Sink sink);

    void process(const float* discriminator, size_t count, float channelPowerDb);

    const Profile& profile() const { return profile_; }

    // Packet length for an iMet packet id; XDATA (0x03) needs its length
    // byte. 0 = not an iMet packet id.
    static size_t packetLength(const uint8_t* bytes, size_t available);

    // CRC-16/CCITT, polynomial 0x1021, initial value 0x1D0F (rs1729 imet1rs).
    static uint16_t crc16(const uint8_t* bytes, size_t length);

private:
    void audioSample(float x, float channelPowerDb);
    void byteDone(uint8_t value, float quality, float channelPowerDb);
    void parse(float channelPowerDb);
    void flush(float channelPowerDb);

    Profile profile_;
    Sink sink_;

    // 1. decimation
    unsigned decimation_;
    double audioRate_;
    std::vector<float> taps_;
    std::vector<float> history_;
    unsigned phase_ = 0;

    // 2. tone detector
    using cd = std::complex<double>;
    size_t window_;               // samples per bit at the audio rate, rounded
    double bitLength_;            // exact samples per bit
    std::vector<cd> markRing_, spaceRing_;
    size_t ringPos_ = 0;
    cd markSum_{0.0, 0.0}, spaceSum_{0.0, 0.0};
    cd markPhasor_{1.0, 0.0}, spacePhasor_{1.0, 0.0};
    cd markStep_, spaceStep_;
    unsigned refresh_ = 0;

    // 3. UART
    enum class State { Hunt, Byte };
    State state_ = State::Hunt;
    uint64_t t_ = 0;              // audio samples so far
    float previousSoft_ = 0.0f;
    double nextSampleAt_ = 0.0;
    int bitIndex_ = 0;            // 0 start, 1..8 data, 9 stop
    uint8_t shift_ = 0;
    float qualitySum_ = 0.0f;

    // 4./5. packets and bursts
    std::vector<uint8_t> bytes_;
    std::vector<float> byteQuality_;
    std::vector<uint8_t> burst_;
    float burstQuality_ = 0.0f;
    unsigned burstPackets_ = 0;
    uint64_t lastPacketAt_ = 0;
    static constexpr double BURST_GAP_S = 0.4;
    static constexpr size_t MAX_BUFFER = 256;
    static constexpr size_t MAX_BURST = 240;
};

}  // namespace owx
