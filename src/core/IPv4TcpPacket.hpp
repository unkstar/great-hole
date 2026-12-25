#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "EndpointTcpPoolProtocol.hpp"

namespace gh::FakeTcpWire {

inline constexpr uint8_t kTcpFin = 0x01;
inline constexpr uint8_t kTcpSyn = 0x02;
inline constexpr uint8_t kTcpRst = 0x04;
inline constexpr uint8_t kTcpPsh = 0x08;
inline constexpr uint8_t kTcpAck = 0x10;

inline constexpr std::size_t kIpv4HeaderLen = 20;
inline constexpr std::size_t kTcpBaseHeaderLen = 20;
inline constexpr std::size_t kMaxTcpHeaderLen = 60;
inline constexpr std::size_t kMaxTcpSegPayload = 1412;
inline constexpr std::size_t kMaxWirePacketLen = kIpv4HeaderLen + kMaxTcpHeaderLen + kMaxTcpSegPayload; // 1492

// Modular 32-bit TCP sequence comparisons (RFC 793 / RFC 1323)
inline bool SeqLt(uint32_t a, uint32_t b) noexcept {
  return static_cast<int32_t>(a - b) < 0;
}
inline bool SeqLe(uint32_t a, uint32_t b) noexcept {
  return static_cast<int32_t>(a - b) <= 0;
}
inline bool SeqGt(uint32_t a, uint32_t b) noexcept {
  return static_cast<int32_t>(a - b) > 0;
}
inline bool SeqGe(uint32_t a, uint32_t b) noexcept {
  return static_cast<int32_t>(a - b) >= 0;
}

inline void WriteU32BE(uint8_t* p, uint32_t v) noexcept {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline uint32_t ReadU32BE(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

struct SeqRange {
  uint32_t begin = 0;
  uint32_t end = 0;
};

struct ParsedTcpPacket {
  uint32_t src_ip = 0; // host byte order (e.g. 0xC6336402 for 198.51.100.2)
  uint32_t dst_ip = 0;
  uint16_t src_port = 0;
  uint16_t dst_port = 0;
  uint32_t seq = 0;
  uint32_t ack = 0;
  uint8_t flags = 0;
  uint16_t window = 0;

  bool has_mss = false;
  uint16_t mss = 0;
  bool has_wscale = false;
  uint8_t wscale = 0;
  bool sack_perm = false;
  bool has_ts = false;
  uint32_t ts_val = 0;
  uint32_t ts_ecr = 0;

  std::array<SeqRange, 4> sacks{};
  std::size_t sack_count = 0;

  std::span<const uint8_t> payload{};
};

struct TcpBuildParams {
  uint32_t src_ip = 0;
  uint32_t dst_ip = 0;
  uint16_t src_port = 0;
  uint16_t dst_port = 0;
  uint32_t seq = 0;
  uint32_t ack = 0;
  uint8_t flags = 0;
  uint16_t window = 16384;
  uint16_t ip_id = 0;

  // Handshake options (when SYN flag is set)
  bool syn_opts = false;
  uint16_t mss = 1460;
  uint8_t wscale = 10;
  bool sack_perm = true;

  // Timestamps (always sent on both SYN and established segments)
  bool has_ts = true;
  uint32_t ts_val = 0;
  uint32_t ts_ecr = 0;

  // Up to 3 SACK blocks on non-SYN segments
  std::span<const SeqRange> sacks{};
  std::span<const uint8_t> payload{};
};

// Endian-neutral RFC 1071 16-bit one's complement sum accumulator
inline uint32_t ChecksumAddBytes(uint32_t sum, const uint8_t* data, std::size_t len) noexcept {
  std::size_t i = 0;
  while (i + 1 < len) {
    sum += (static_cast<uint32_t>(data[i]) << 8) | static_cast<uint32_t>(data[i + 1]);
    i += 2;
  }
  if (i < len) {
    sum += static_cast<uint32_t>(data[i]) << 8;
  }
  return sum;
}

inline uint16_t ChecksumFinalize(uint32_t sum) noexcept {
  while ((sum >> 16) != 0) {
    sum = (sum & 0xFFFFu) + (sum >> 16);
  }
  uint16_t res = static_cast<uint16_t>(~sum & 0xFFFFu);
  return res;
}

inline uint16_t ComputeIpv4HeaderChecksum(const uint8_t* ip_hdr, std::size_t ihl_bytes) noexcept {
  uint32_t sum = ChecksumAddBytes(0, ip_hdr, ihl_bytes);
  return ChecksumFinalize(sum);
}

inline uint16_t ComputeTcpChecksum(uint32_t src_ip, uint32_t dst_ip, const uint8_t* tcp_seg,
                                   std::size_t tcp_len) noexcept {
  uint32_t sum = 0;
  sum += (src_ip >> 16) & 0xFFFFu;
  sum += src_ip & 0xFFFFu;
  sum += (dst_ip >> 16) & 0xFFFFu;
  sum += dst_ip & 0xFFFFu;
  sum += 6u; // IPPROTO_TCP
  sum += static_cast<uint32_t>(tcp_len);
  sum = ChecksumAddBytes(sum, tcp_seg, tcp_len);
  return ChecksumFinalize(sum);
}

// Encodes a complete IPv4 + TCP packet into out_buf (capacity >= kMaxWirePacketLen).
// Returns total IPv4 packet byte length, or 0 if payload exceeds budget.
inline std::size_t BuildIpv4TcpPacket(const TcpBuildParams& p, uint8_t* out_buf, std::size_t out_cap) noexcept {
  uint8_t opts[40];
  std::size_t opt_len = 0;

  if (p.syn_opts) {
    // Standard Linux SYN option order (20 bytes): MSS(4) + SACK_PERM(2) + TS(10) + NOP(1) + WSCALE(3)
    opts[0] = 2;
    opts[1] = 4;
    TcpPoolProto::WriteU16BE(opts + 2, p.mss);
    opt_len = 4;

    if (p.sack_perm) {
      opts[opt_len++] = 4;
      opts[opt_len++] = 2;
    } else {
      opts[opt_len++] = 1;
      opts[opt_len++] = 1;
    }

    if (p.has_ts) {
      opts[opt_len++] = 8;
      opts[opt_len++] = 10;
      WriteU32BE(opts + opt_len, p.ts_val);
      WriteU32BE(opts + opt_len + 4, p.ts_ecr);
      opt_len += 8;
    }

    opts[opt_len++] = 1; // NOP
    opts[opt_len++] = 3; // WSCALE
    opts[opt_len++] = 3;
    opts[opt_len++] = p.wscale;

    while ((opt_len & 3u) != 0) {
      opts[opt_len++] = 1;
    }
  } else {
    if (p.has_ts) {
      opts[opt_len++] = 1; // NOP
      opts[opt_len++] = 1; // NOP
      opts[opt_len++] = 8; // TS
      opts[opt_len++] = 10;
      WriteU32BE(opts + opt_len, p.ts_val);
      WriteU32BE(opts + opt_len + 4, p.ts_ecr);
      opt_len += 8;
    }
    const std::size_t scnt = std::min<std::size_t>(p.sacks.size(), 3);
    if (scnt > 0) {
      opts[opt_len++] = 1; // NOP
      opts[opt_len++] = 1; // NOP
      opts[opt_len++] = 5; // SACK
      opts[opt_len++] = static_cast<uint8_t>(2 + 8 * scnt);
      for (std::size_t i = 0; i < scnt; ++i) {
        WriteU32BE(opts + opt_len, p.sacks[i].begin);
        WriteU32BE(opts + opt_len + 4, p.sacks[i].end);
        opt_len += 8;
      }
    }
    while ((opt_len & 3u) != 0) {
      opts[opt_len++] = 1;
    }
  }

  const std::size_t tcp_hdr_len = kTcpBaseHeaderLen + opt_len;
  const std::size_t tcp_total_len = tcp_hdr_len + p.payload.size();
  const std::size_t ip_total_len = kIpv4HeaderLen + tcp_total_len;
  if (tcp_hdr_len > kMaxTcpHeaderLen || ip_total_len > out_cap || ip_total_len > 65535) {
    return 0;
  }

  // IPv4 Header (20 bytes, DF=1)
  out_buf[0] = 0x45; // Version=4, IHL=5
  out_buf[1] = 0x00; // DSCP/ECN
  TcpPoolProto::WriteU16BE(out_buf + 2, static_cast<uint16_t>(ip_total_len));
  TcpPoolProto::WriteU16BE(out_buf + 4, p.ip_id);
  TcpPoolProto::WriteU16BE(out_buf + 6, 0x4000); // DF=1
  out_buf[8] = 64;                               // TTL
  out_buf[9] = 6;                                // IPPROTO_TCP
  out_buf[10] = 0;
  out_buf[11] = 0;
  WriteU32BE(out_buf + 12, p.src_ip);
  WriteU32BE(out_buf + 16, p.dst_ip);
  const uint16_t ip_csum = ComputeIpv4HeaderChecksum(out_buf, kIpv4HeaderLen);
  TcpPoolProto::WriteU16BE(out_buf + 10, ip_csum);

  // TCP Header
  uint8_t* th = out_buf + kIpv4HeaderLen;
  TcpPoolProto::WriteU16BE(th + 0, p.src_port);
  TcpPoolProto::WriteU16BE(th + 2, p.dst_port);
  WriteU32BE(th + 4, p.seq);
  WriteU32BE(th + 8, p.ack);
  th[12] = static_cast<uint8_t>(((tcp_hdr_len / 4u) & 0x0Fu) << 4);
  th[13] = p.flags;
  TcpPoolProto::WriteU16BE(th + 14, p.window);
  th[16] = 0;
  th[17] = 0;
  th[18] = 0; // urgent_ptr
  th[19] = 0;

  if (opt_len > 0) {
    std::memcpy(th + kTcpBaseHeaderLen, opts, opt_len);
  }
  if (!p.payload.empty()) {
    std::memcpy(th + tcp_hdr_len, p.payload.data(), p.payload.size());
  }

  const uint16_t tcp_csum = ComputeTcpChecksum(p.src_ip, p.dst_ip, th, tcp_total_len);
  TcpPoolProto::WriteU16BE(th + 16, tcp_csum);
  return ip_total_len;
}

// Parses an IPv4 + TCP packet (supports variable IPv4 IHL and TCP options).
// When verify_checksum is true, validates both IPv4 header and TCP pseudo-header checksums.
inline bool ParseIpv4TcpPacket(std::span<const uint8_t> raw, ParsedTcpPacket& out,
                               bool verify_checksum = true) noexcept {
  if (raw.size() < kIpv4HeaderLen + kTcpBaseHeaderLen) {
    return false;
  }
  const uint8_t* ip = raw.data();
  if ((ip[0] >> 4) != 4) {
    return false;
  }
  const std::size_t ihl = static_cast<std::size_t>(ip[0] & 0x0Fu) * 4u;
  if (ihl < kIpv4HeaderLen || raw.size() < ihl + kTcpBaseHeaderLen) {
    return false;
  }
  if (ip[9] != 6) { // Must be IPPROTO_TCP
    return false;
  }
  const std::size_t tot_len = TcpPoolProto::ReadU16BE(ip + 2);
  if (tot_len < ihl + kTcpBaseHeaderLen || tot_len > raw.size()) {
    return false;
  }
  // Ignore fragmented outer IPv4 packets
  const uint16_t frag = TcpPoolProto::ReadU16BE(ip + 6);
  if ((frag & 0x3FFFu) != 0) {
    return false;
  }
  if (verify_checksum && ComputeIpv4HeaderChecksum(ip, ihl) != 0) {
    return false;
  }

  out = ParsedTcpPacket{};
  out.src_ip = ReadU32BE(ip + 12);
  out.dst_ip = ReadU32BE(ip + 16);

  const uint8_t* th = ip + ihl;
  const std::size_t tcp_total_len = tot_len - ihl;
  const std::size_t doff = static_cast<std::size_t>((th[12] >> 4) & 0x0Fu) * 4u;
  if (doff < kTcpBaseHeaderLen || doff > tcp_total_len) {
    return false;
  }
  if (verify_checksum && ComputeTcpChecksum(out.src_ip, out.dst_ip, th, tcp_total_len) != 0) {
    return false;
  }

  out.src_port = TcpPoolProto::ReadU16BE(th + 0);
  out.dst_port = TcpPoolProto::ReadU16BE(th + 2);
  out.seq = ReadU32BE(th + 4);
  out.ack = ReadU32BE(th + 8);
  out.flags = th[13];
  out.window = TcpPoolProto::ReadU16BE(th + 14);

  // Parse TCP options
  std::size_t off = kTcpBaseHeaderLen;
  while (off < doff) {
    const uint8_t kind = th[off];
    if (kind == 0) { // EOL
      break;
    }
    if (kind == 1) { // NOP
      ++off;
      continue;
    }
    if (off + 2 > doff) {
      return false;
    }
    const uint8_t olen = th[off + 1];
    if (olen < 2 || off + olen > doff) {
      return false;
    }
    if (kind == 2 && olen == 4) {
      out.has_mss = true;
      out.mss = TcpPoolProto::ReadU16BE(th + off + 2);
    } else if (kind == 3 && olen == 3) {
      out.has_wscale = true;
      out.wscale = std::min<uint8_t>(th[off + 2], 14);
    } else if (kind == 4 && olen == 2) {
      out.sack_perm = true;
    } else if (kind == 8 && olen == 10) {
      out.has_ts = true;
      out.ts_val = ReadU32BE(th + off + 2);
      out.ts_ecr = ReadU32BE(th + off + 6);
    } else if (kind == 5 && olen >= 10 && ((olen - 2) % 8 == 0)) {
      const std::size_t blocks = (olen - 2) / 8;
      for (std::size_t b = 0; b < blocks && out.sack_count < out.sacks.size(); ++b) {
        const uint32_t s_beg = ReadU32BE(th + off + 2 + b * 8);
        const uint32_t s_end = ReadU32BE(th + off + 6 + b * 8);
        if (SeqLt(s_beg, s_end)) {
          out.sacks[out.sack_count++] = SeqRange{s_beg, s_end};
        }
      }
    }
    off += olen;
  }

  out.payload = std::span<const uint8_t>(th + doff, tcp_total_len - doff);
  return true;
}

} // namespace gh::FakeTcpWire
