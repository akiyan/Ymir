#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/saturn.hpp>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <poll.h>
#include <unistd.h>

namespace {

constexpr size_t kPacketSize = 0x1000; // Also advertised in qSupported.
constexpr char kHex[] = "0123456789abcdef";

void AppendByte(std::string &out, uint8_t value) {
    out += kHex[value >> 4];
    out += kHex[value & 0xf];
}

void AppendRegister(std::string &out, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        AppendByte(out, value >> shift);
    }
}

bool ParseHex(std::string_view text, uint32_t &value) {
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    return ec == std::errc{} && end == text.data() + text.size();
}

int ReadByte() {
    unsigned char byte;
    ssize_t count;
    do {
        count = read(STDIN_FILENO, &byte, 1);
    } while (count < 0 && errno == EINTR);
    return count == 1 ? byte : -1;
}

bool WriteAll(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t count = write(fd, text.data(), text.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        text.remove_prefix(count);
    }
    return true;
}

class GDBSession {
public:
    GDBSession(ymir::Saturn &saturn, int output) : m_saturn(saturn), m_output(output) {}

    void Run() {
        m_saturn.EnableDebugTracing(true);
        m_saturn.SetDebugBreakRaisedCallback({this, [](const ymir::debug::DebugBreakInfo &, void *ctx) {
                                                  static_cast<GDBSession *>(ctx)->m_stopped = true;
                                              }});
        std::string packet;
        while (Receive(packet)) {
            const std::string reply = Dispatch(packet);
            if (!m_connected || !Send(reply) || packet == "D") {
                break;
            }
        }
        m_saturn.SetDebugBreakRaisedCallback({});
    }

private:
    bool Receive(std::string &packet) {
        for (int byte; (byte = ReadByte()) >= 0;) {
            if (byte == '-') {
                if (!WriteAll(m_output, m_lastFrame)) {
                    return false;
                }
            } else if (byte == 3) {
                packet.assign(1, '\x03');
                return true;
            } else if (byte == '$') {
                packet.clear();
                uint8_t checksum = 0;
                while ((byte = ReadByte()) >= 0 && byte != '#') {
                    if (packet.size() <= kPacketSize) {
                        packet += static_cast<char>(byte);
                    }
                    checksum += byte;
                }
                const int hi = byte >= 0 ? ReadByte() : -1;
                const int lo = hi >= 0 ? ReadByte() : -1;
                if (lo < 0) {
                    return false;
                }
                const char digits[] = {static_cast<char>(hi), static_cast<char>(lo)};
                uint32_t received = 0;
                const bool valid = packet.size() <= kPacketSize && ParseHex({digits, 2}, received) && received == checksum;
                if (!WriteAll(m_output, valid ? "+" : "-")) {
                    return false;
                }
                if (valid) {
                    return true;
                }
            }
        }
        return false;
    }

    bool Send(std::string_view reply) {
        m_lastFrame = '$';
        m_lastFrame += reply;
        m_lastFrame += '#';
        uint8_t checksum = 0;
        for (const unsigned char byte : reply) {
            checksum += byte;
        }
        AppendByte(m_lastFrame, checksum);
        return WriteAll(m_output, m_lastFrame);
    }

    std::string Dispatch(std::string_view packet) {
        const auto &probe = m_saturn.masterSH2.GetProbe();
        if (packet.starts_with("qSupported")) {
            return "PacketSize=1000";
        }
        if (packet == "qAttached") return "1";
        if (packet == "qC") return "QC1";
        if (packet == "qfThreadInfo") return "m1";
        if (packet == "qsThreadInfo") return "l";
        if (packet == "Hc-1" || packet == "Hc0" || packet == "Hc1" || packet == "Hg0" || packet == "Hg1" ||
            packet == "T1" || packet == "D") return "OK";
        if (packet == "?") return m_stopReply;
        if (packet == "\x03") return m_stopReply = "S02";
        if (packet == "g") {
            // GDB's sh2 register numbering: R0–R15, PC, PR, GBR, VBR, MACH, MACL, SR.
            std::string result;
            for (uint32_t r : probe.R()) {
                AppendRegister(result, r);
            }
            for (uint32_t reg : {probe.PC(), probe.PR(), probe.GBR(), probe.VBR(), probe.MAC().H, probe.MAC().L,
                                 probe.SR().u32}) {
                AppendRegister(result, reg);
            }
            return result;
        }
        if (packet.starts_with('m')) {
            const size_t comma = packet.find(',');
            uint32_t address, length;
            if (comma == packet.npos || !ParseHex(packet.substr(1, comma - 1), address) ||
                !ParseHex(packet.substr(comma + 1), length) || length > kPacketSize / 2 ||
                (length && length - 1 > std::numeric_limits<uint32_t>::max() - address)) {
                return "E01";
            }
            std::string result;
            result.reserve(length * 2);
            for (uint32_t i = 0; i < length; ++i) {
                AppendByte(result, probe.MemPeekByte(address + i, false));
            }
            return result;
        }
        if (packet == "s") {
            m_saturn.StepMasterSH2();
            return m_stopReply = "S05";
        }
        if (packet == "c") {
            return Continue();
        }
        if (packet.starts_with("Z0,") || packet.starts_with("z0,")) {
            const size_t comma = packet.find(',', 3);
            uint32_t address;
            if (comma == packet.npos || !ParseHex(packet.substr(3, comma - 3), address) || (address & 1) != 0 ||
                packet.substr(comma + 1) != "2") {
                return "E01";
            }
            if (packet.front() == 'Z') {
                m_saturn.masterSH2.AddBreakpoint(address);
            } else {
                m_saturn.masterSH2.RemoveBreakpoint(address);
            }
            return "OK";
        }
        if (packet == "k") m_connected = false;
        return {}; // Unsupported packets must receive an empty reply.
    }

    std::string Continue() {
        auto &cpu = m_saturn.masterSH2;
        m_stopped = cpu.IsBreakpointSet(cpu.GetProbe().PC());
        while (!m_stopped) {
            // Only the asynchronous interrupt byte is expected while running.
            pollfd input{STDIN_FILENO, POLLIN, 0};
            const int ready = poll(&input, 1, 0);
            if (ready > 0) {
                const int byte = ReadByte();
                if (byte < 0) {
                    m_connected = false;
                    return {};
                }
                if (byte == 3) {
                    return m_stopReply = "S02";
                }
            } else if (ready < 0 && errno != EINTR) {
                m_connected = false;
                return {};
            }
            m_saturn.RunFrame();
        }
        return m_stopReply = "S05";
    }

    ymir::Saturn &m_saturn;
    int m_output;
    bool m_connected = true;
    bool m_stopped = false;
    std::string m_stopReply = "S05";
    std::string m_lastFrame;
};

bool LoadMedia(ymir::Saturn &saturn, std::string_view biosPath, std::string_view discPath) {
    if (!biosPath.empty()) {
        std::array<uint8_t, ymir::sys::kIPLSize> rom;
        std::ifstream bios(std::string{biosPath}, std::ios::binary);
        if (!bios.read(reinterpret_cast<char *>(rom.data()), rom.size()) || bios.peek() != std::ifstream::traits_type::eof()) {
            std::cerr << "Expected a 512 KiB Saturn BIOS: " << biosPath << '\n';
            return false;
        }
        saturn.LoadIPL(rom);
        // Boot as an initialized console; there is no controller for the BIOS clock setup screen.
        saturn.SMPC.LoadPersistentData({.STE = true});
        saturn.Reset(true);
    }
    if (!discPath.empty()) {
        ymir::media::Disc disc;
        if (!ymir::media::LoadDisc(discPath, disc, false, [](ymir::media::MessageType type, std::string message) {
                if (type == ymir::media::MessageType::Error || type == ymir::media::MessageType::NotValid) {
                    std::cerr << message << '\n';
                }
            })) {
            std::cerr << "Could not load disc: " << discPath << '\n';
            return false;
        }
        saturn.LoadDisc(std::move(disc));
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    constexpr std::string_view usage = "Usage: ymir-gdb [--bios PATH [--disc PATH]]\n";
    std::string_view biosPath, discPath;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" && argc == 2) {
            std::cerr << usage;
            return 0;
        }
        if ((arg != "--bios" && arg != "--disc") || i + 1 == argc) {
            std::cerr << usage;
            return 2;
        }
        auto &path = arg == "--bios" ? biosPath : discPath;
        path = argv[++i];
    }
    if (biosPath.empty() && !discPath.empty()) {
        std::cerr << "--disc requires --bios\n";
        return 2;
    }

    // Keep the original stdout solely for RSP, even with core dev logging enabled.
    const int output = dup(STDOUT_FILENO);
    if (output < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        std::cerr << "Could not reserve stdout for GDB packets\n";
        return 1;
    }
    std::signal(SIGPIPE, SIG_IGN);

    auto saturn = std::make_unique<ymir::Saturn>();
    if (!LoadMedia(*saturn, biosPath, discPath)) {
        return 1;
    }
    GDBSession(*saturn, output).Run();
    close(output);
}
