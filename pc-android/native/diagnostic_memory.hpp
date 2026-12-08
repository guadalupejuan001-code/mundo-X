#pragma once

#include <cstddef>

namespace cosmic_pc {

// Diagnostic reads are bounded and never observe device or external backing
// providers. Callers must own the machine's quiescent memory/CPU snapshot.
inline constexpr std::size_t kDiagnosticReadMaxBytes = 4096;

enum class DiagnosticReadStatus {
  Ok,
  InvalidRange,
  DeviceOrUnverified,
  QuantumBound,
  MediaUnavailable,
  BackingUnavailable,
  DecodeFailed
};

inline const char* diagnostic_read_status_name(DiagnosticReadStatus status) noexcept {
  switch (status) {
    case DiagnosticReadStatus::Ok: return "ok";
    case DiagnosticReadStatus::InvalidRange: return "invalid_range";
    case DiagnosticReadStatus::DeviceOrUnverified: return "device_or_unverified";
    case DiagnosticReadStatus::QuantumBound: return "quantum_bound";
    case DiagnosticReadStatus::MediaUnavailable: return "media_unavailable";
    case DiagnosticReadStatus::BackingUnavailable: return "backing_unavailable";
    case DiagnosticReadStatus::DecodeFailed: return "decode_failed";
  }
  return "invalid_status";
}

}  // namespace cosmic_pc
