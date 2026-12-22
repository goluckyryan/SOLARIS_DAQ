#ifndef BROKER_PROTOCOL_H
#define BROKER_PROTOCOL_H

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "macro.h"   // DrainTimeoutMs, for StopReplyTimeoutMs below

//=== How long a client may sit waiting for a STOP reply.
/// The stop handler waits for every board's read thread to drain, capped at DrainTimeoutMs, so the
/// answer to a slow stop is legitimately LATE rather than lost: the ordinary socket timeout is
/// shorter than that, and a REQ reply nobody received is worse than a timeout -- the request stays
/// unsettled and the next command is answered with this stale reply, putting every later command
/// one answer off. Named against the cap so a test can assert the relationship instead of hoping
/// two literals stay tuned together (tests/check_drain_provenance.cpp).
#define StopReplyTimeoutMs (DrainTimeoutMs + 5000)

//=== Default ZMQ endpoints
constexpr const char* DEFAULT_CMD_ENDPOINT_SERVER = "tcp://*:5555";
constexpr const char* DEFAULT_PUB_ENDPOINT_SERVER = "tcp://*:5556";
constexpr const char* DEFAULT_CMD_ENDPOINT_CLIENT = "tcp://localhost:5555";
constexpr const char* DEFAULT_PUB_ENDPOINT_CLIENT = "tcp://localhost:5556";

constexpr float DEFAULT_SCALAR_INTERVAL_SEC = 2.0f;

//=== Request message types (client → broker, REQ socket)
enum MsgType : uint8_t {
  // Digitizer management
  REQ_OPEN_DIGI        = 0x01,
  REQ_CLOSE_DIGI       = 0x02,
  REQ_LIST_DIGI        = 0x03,

  // Parameter access
  REQ_READ_VALUE       = 0x10,
  REQ_WRITE_VALUE      = 0x12,
  REQ_SEND_COMMAND     = 0x14,

  // Acquisition control
  REQ_START_ACQ        = 0x20,
  REQ_STOP_ACQ         = 0x21,
  REQ_SET_DATA_FORMAT  = 0x22,
  REQ_GET_ACQ_STATUS   = 0x23,

  // File I/O (broker-side saving)
  REQ_OPEN_FILE        = 0x30,
  REQ_CLOSE_FILE       = 0x31,
  REQ_SET_SAVE_DATA    = 0x32,
  REQ_GET_FILE_STATUS  = 0x33,

  // Settings
  REQ_READ_ALL_SETTINGS  = 0x40,
  REQ_SAVE_SETTINGS_FILE = 0x41,
  REQ_LOAD_SETTINGS_FILE = 0x42,

  // Info
  REQ_GET_DIGI_INFO    = 0x50,

  // Lifecycle
  REQ_PING             = 0xF0,
  REQ_SHUTDOWN         = 0xFF,
};

//=== Response message types (broker → client, REP socket)
enum RspType : uint8_t {
  RSP_OK               = 0x80,
  RSP_ERROR            = 0x81,
  RSP_DIGI_LIST        = 0x82,
  RSP_VALUE            = 0x83,
  RSP_DIGI_INFO        = 0x84,
  RSP_ACQ_STATUS       = 0x85,
  RSP_FILE_STATUS      = 0x86,
  RSP_SETTINGS         = 0x87,   // bulk cache dump: u32 count, then count x (string path, string value)
  RSP_PONG             = 0xF0,
};

//=== Broadcast message types (broker → all clients, PUB socket)
enum PubType : uint8_t {
  PUB_SCALAR           = 0xC0,
  PUB_HIT_SUMMARY      = 0xC1,
  PUB_TRACE            = 0xC2,
  PUB_STATUS_CHANGE    = 0xC3,
  PUB_LOG_MESSAGE      = 0xC4,
  PUB_PARAM_CHANGED    = 0xC5,   // u8 digi, string path, string value -- server-side write by ANY client
};

//=== Status change events (payload of PUB_STATUS_CHANGE)
enum StatusEvent : uint8_t {
  EVT_ACQ_STARTED      = 0x01,
  EVT_ACQ_STOPPED      = 0x02,
  EVT_FILE_OPENED      = 0x03,
  EVT_FILE_CLOSED      = 0x04,
  EVT_DIGI_OPENED      = 0x05,
  EVT_DIGI_CLOSED      = 0x06,
  EVT_SETTINGS_DIRTY   = 0x07,   // many parameters changed at once (Reset / LoadSettings); clients should bulk-refetch
};

//=== Special index meaning "all digitizers"
constexpr uint8_t ALL_DIGITIZERS = 0xFF;

//^======================================================
// Binary serialization helpers (little-endian, inline)
//^======================================================

inline void PackU8(std::vector<uint8_t>& buf, uint8_t val) {
  buf.push_back(val);
}

inline void PackU16(std::vector<uint8_t>& buf, uint16_t val) {
  buf.push_back(static_cast<uint8_t>(val & 0xFF));
  buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
}

inline void PackU32(std::vector<uint8_t>& buf, uint32_t val) {
  buf.push_back(static_cast<uint8_t>(val & 0xFF));
  buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
  buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
  buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
}

inline void PackU64(std::vector<uint8_t>& buf, uint64_t val) {
  for (int i = 0; i < 8; i++) {
    buf.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
  }
}

inline void PackFloat(std::vector<uint8_t>& buf, float val) {
  uint32_t u;
  memcpy(&u, &val, 4);
  PackU32(buf, u);
}

inline void PackString(std::vector<uint8_t>& buf, const std::string& s) {
  PackU16(buf, static_cast<uint16_t>(s.size()));
  buf.insert(buf.end(), s.begin(), s.end());
}

// Pack message header: msgType + flags(0)
inline void PackHeader(std::vector<uint8_t>& buf, uint8_t msgType) {
  PackU8(buf, msgType);
  PackU8(buf, 0); // flags reserved
}

//--- Unpack helpers (read from pointer, advance offset) ---

inline uint8_t UnpackU8(const uint8_t* p, size_t& off) {
  return p[off++];
}

inline uint16_t UnpackU16(const uint8_t* p, size_t& off) {
  uint16_t val = static_cast<uint16_t>(p[off]) |
                 (static_cast<uint16_t>(p[off + 1]) << 8);
  off += 2;
  return val;
}

inline uint32_t UnpackU32(const uint8_t* p, size_t& off) {
  uint32_t val = static_cast<uint32_t>(p[off]) |
                 (static_cast<uint32_t>(p[off + 1]) << 8) |
                 (static_cast<uint32_t>(p[off + 2]) << 16) |
                 (static_cast<uint32_t>(p[off + 3]) << 24);
  off += 4;
  return val;
}

inline uint64_t UnpackU64(const uint8_t* p, size_t& off) {
  uint64_t val = 0;
  for (int i = 0; i < 8; i++) {
    val |= static_cast<uint64_t>(p[off + i]) << (i * 8);
  }
  off += 8;
  return val;
}

inline float UnpackFloat(const uint8_t* p, size_t& off) {
  uint32_t u = UnpackU32(p, off);
  float val;
  memcpy(&val, &u, 4);
  return val;
}

inline std::string UnpackString(const uint8_t* p, size_t& off) {
  uint16_t len = UnpackU16(p, off);
  std::string s(reinterpret_cast<const char*>(p + off), len);
  off += len;
  return s;
}

// Unpack header: returns msgType, advances offset past flags
inline uint8_t UnpackHeader(const uint8_t* p, size_t& off) {
  uint8_t msgType = UnpackU8(p, off);
  UnpackU8(p, off); // skip flags
  return msgType;
}

//^=================================
/// RSP_OK with an optional note on the end: the reply to a command that succeeded but has something
/// to report. Only REQ_STOP_ACQ uses it today -- its note names the boards that were still draining
/// when the daemon's cap ran out, which the client cannot observe but the run record has to carry.
///
/// An optional tail rather than a new message type, deliberately: an older client reads the header
/// and is happy, an older daemon sends no tail and is read as "nothing to report", which for it is
/// the truth (it never force-reports a late drain). A new RSP_* type would turn either mismatch into
/// "unexpected response type" -- and this protocol has no version field to negotiate one with.
inline std::vector<uint8_t> PackOK(const std::string& note = "") {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_OK);
  if (!note.empty()) PackString(buf, note);
  return buf;
}

/// The note PackOK() appended. Empty for a bare RSP_OK, which is both the healthy answer and the
/// answer from a daemon that predates the note.
inline std::string UnpackOKNote(const std::vector<uint8_t>& rsp) {
  size_t off = 2;                     // past the two bytes PackHeader() wrote
  if (rsp.size() <= off) return "";
  return UnpackString(rsp.data(), off);
}

#endif // BROKER_PROTOCOL_H
