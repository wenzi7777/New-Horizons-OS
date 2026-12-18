#include "EspNowOtaReceiver.h"

#include "AirtimeArbiter.h"

#include <cstring>
#include <esp_now.h>
#include <Update.h>

#include "Config.h"
#include "EspNowFrame.h"
#include "JsonUtils.h"
#include "OtaManifest.h"
#include "VersionCompare.h"

namespace nhos {

void EspNowOtaReceiver::begin(DeviceConfig& deviceConfig, const uint8_t hubMac[6]) {
  deviceConfig_ = &deviceConfig;
  memcpy(hubMac_, hubMac, 6);
  manifestUrl_ = deviceConfig_->resolvedManifestUrl();
}

void EspNowOtaReceiver::startBootCheck() {
  if (bootCheckStarted_ || deviceConfig_ == nullptr) return;
  bootCheckStarted_ = true;
  manifestUrl_ = deviceConfig_->resolvedManifestUrl();
  if (!deviceConfig_->data().ota.autoApplyOnBoot) {
    Serial.println(F("[espnow_ota] auto_ota_disabled"));
    phase_ = Phase::kFinished;
    return;
  }
  applyRequested_ = true;  // boot path always applies -- mirrors autoApplyOnBoot
  operation_ = "apply_update";
  bootCheckPending_ = true;
}

bool EspNowOtaReceiver::startOnDemand(const String& manifestUrl, bool apply) {
  if (deviceConfig_ == nullptr) {
    return false;  // begin() not called yet -- not paired with a Hub
  }
  // Refuse while a check or transfer is already running rather than
  // stomping on its state (an interrupted kRelaying would leave the flash
  // image half-written).
  if (phase_ == Phase::kAwaitingManifestReply || phase_ == Phase::kAwaitingRelayStartReply ||
      phase_ == Phase::kRelaying) {
    return false;
  }
  // Re-resolved every time: the channel may have changed since begin().
  manifestUrl_ = manifestUrl.isEmpty() ? deviceConfig_->resolvedManifestUrl() : manifestUrl;
  applyRequested_ = apply;
  operation_ = apply ? "apply_update" : "check_update";
  updateAvailable_ = false;
  lastError_ = "";
  lastResult_ = "";
  pendingVersion_ = "";
  pendingUrl_ = "";
  pendingChangelogUrl_ = "";
  pendingSize_ = 0;
  totalChunks_ = 0;
  nextExpectedChunk_ = 0;
  // kIdle + bootCheckPending_ is exactly what service()'s idle branch
  // consumes to fire the manifest request on the next loop() iteration.
  phase_ = Phase::kIdle;
  bootCheckPending_ = true;
  return true;
}

bool EspNowOtaReceiver::requestCheck(const String& manifestUrl) {
  return startOnDemand(manifestUrl, /*apply=*/false);
}

bool EspNowOtaReceiver::requestApply(const String& manifestUrl) {
  return startOnDemand(manifestUrl, /*apply=*/true);
}

const char* EspNowOtaReceiver::phaseName() const {
  switch (phase_) {
    case Phase::kAwaitingManifestReply: return "checking";
    case Phase::kAwaitingRelayStartReply: return "starting";
    case Phase::kRelaying: return "downloading";
    case Phase::kFinished:
      if (!lastError_.isEmpty()) return "error";
      return updateAvailable_ ? "ready" : "current";
    case Phase::kIdle:
    default: return "idle";
  }
}

String EspNowOtaReceiver::statusJson() const {
  String s = "{";
  s.reserve(384);
  bool first = true;
  jsonStringField(s, "phase", String(phaseName()), first);
  jsonStringField(s, "operation", operation_, first);
  jsonBoolField(s, "available", updateAvailable_, first);
  jsonStringField(s, "version", pendingVersion_, first);
  jsonStringField(s, "url", pendingUrl_, first);
  jsonUnsignedField(s, "size", static_cast<unsigned long>(pendingSize_), first);
  jsonStringField(s, "changelog_url", pendingChangelogUrl_, first);
  jsonStringField(s, "manifest_url", manifestUrl_, first);
  jsonStringField(s, "current_file", phase_ == Phase::kRelaying ? "firmware" : "", first);
  jsonUnsignedField(s, "total_chunks", totalChunks_, first);
  jsonUnsignedField(s, "applied_chunks", nextExpectedChunk_, first);
  jsonStringField(s, "transport", "espnow_relay", first);
  jsonStringField(s, "last_error", lastError_, first);
  jsonStringField(s, "last_result", lastResult_, first);
  jsonBoolField(s, "reboot_required", false, first);
  s += "}";
  return s;
}

void EspNowOtaReceiver::sendHubRequest(const String& json) {
  // This used to fire every fragment back-to-back in a loop -- the exact
  // shape that has silently dropped fragments three times before on this
  // project. It only ever got away with it because a fetch_manifest /
  // ota_relay_start JSON usually fits in one 240-byte fragment; a longer
  // manifest URL would have made it the fourth. The arbiter owns the paced
  // burst buffer now, so the local static array is gone too.
  //
  // The ~4KB fragment scratch this function used to keep as a local static
  // is gone: the arbiter fragments straight into the single shared burst
  // buffer, so there is no second copy of it anywhere.
  if (arbiter_ == nullptr) {
    return;
  }
  arbiter_->beginPacedBurstFromBytes(AirtimeClass::OtaRelay, hubMac_,
                                     reinterpret_cast<const uint8_t*>(json.c_str()),
                                     json.length(), kEspNowFragTypeHubRequest);
}

void EspNowOtaReceiver::sendManifestRequest() {
  String req = "{";
  bool first = true;
  jsonStringField(req, "hub_req", "fetch_manifest", first);
  jsonStringField(req, "manifest_url", manifestUrl_, first);
  req += "}";
  sendHubRequest(req);
}

void EspNowOtaReceiver::sendRelayStartRequest() {
  String req = "{";
  bool first = true;
  jsonStringField(req, "hub_req", "ota_relay_start", first);
  jsonStringField(req, "url", pendingUrl_, first);
  jsonStringField(req, "sha256", pendingSha256_, first);
  jsonUnsignedField(req, "size", static_cast<unsigned long>(pendingSize_), first);
  req += "}";
  sendHubRequest(req);
}

void EspNowOtaReceiver::sendChunkAck(uint16_t chunkIndex) {
  const uint8_t payload[kOtaChunkAckLen] = {
      kOtaChunkAckMagic,
      static_cast<uint8_t>(chunkIndex & 0xFF),
      static_cast<uint8_t>((chunkIndex >> 8) & 0xFF),
  };
  arbiter_->send(AirtimeClass::OtaRelay, hubMac_, payload, sizeof(payload));
}

void EspNowOtaReceiver::service() {
  if (phase_ == Phase::kIdle) {
    if (bootCheckPending_) {
      bootCheckPending_ = false;
      sendManifestRequest();
      phase_ = Phase::kAwaitingManifestReply;
      requestSentMs_ = millis();
      requestAttempts_ = 1;
    }
    return;
  }

  if (phase_ == Phase::kAwaitingManifestReply || phase_ == Phase::kAwaitingRelayStartReply) {
    if (millis() - requestSentMs_ < kHubRequestResendIntervalMs) return;
    if (requestAttempts_ >= kHubRequestMaxAttempts) {
      Serial.println(F("[espnow_ota] hub_request_timeout"));
      lastError_ = "hub_request_timeout";
      logFailure("hub_request_timeout", LogLevel::Warn);
      phase_ = Phase::kFinished;
      return;
    }
    if (phase_ == Phase::kAwaitingManifestReply) {
      sendManifestRequest();
    } else {
      sendRelayStartRequest();
    }
    requestSentMs_ = millis();
    ++requestAttempts_;
    return;
  }

  // kRelaying advances from handleOtaChunkFrame() (chunk-by-chunk, Hub-paced
  // stop-and-wait); all it needs here is a way out if the Hub stops sending.
  // kFinished is terminal until the next check or apply.
  if (phase_ == Phase::kRelaying && otaRelayIdleExpired(millis(), lastRelayProgressMs_)) {
    abortRelay("relay_timeout");
  }
}

void EspNowOtaReceiver::handleHubRequestFrame(const uint8_t* data, size_t len) {
  const String payload(reinterpret_cast<const char*>(data), len);
  String hubReq;
  jsonExtractString(payload, "hub_req", hubReq);
  if (hubReq == "fetch_manifest") {
    if (phase_ != Phase::kAwaitingManifestReply) return;  // stale/duplicate reply -- ignore
    handleManifestReply(payload);
    return;
  }
  if (hubReq == "ota_relay_start") {
    if (phase_ != Phase::kAwaitingRelayStartReply) return;
    handleRelayStartReply(payload);
    return;
  }
}

void EspNowOtaReceiver::handleManifestReply(const String& payload) {
  bool ok = false;
  jsonExtractBool(payload, "ok", ok);
  if (!ok) {
    String err;
    jsonExtractString(payload, "error", err);
    Serial.print(F("[espnow_ota] fetch_manifest_failed error="));
    Serial.println(err);
    lastError_ = err.isEmpty() ? String("fetch_manifest_failed") : err;
    phase_ = Phase::kFinished;
    return;
  }
  String manifest;
  if (!jsonExtractObject(payload, "manifest", manifest)) {
    Serial.println(F("[espnow_ota] fetch_manifest_reply_malformed"));
    lastError_ = "fetch_manifest_reply_malformed";
    phase_ = Phase::kFinished;
    return;
  }
  const String protocol = jsonExtractString(manifest, "protocol", "");
  const String model = jsonExtractString(manifest, "model", "");
  if (protocol != kProtocolName) {
    Serial.println(F("[espnow_ota] protocol_mismatch"));
    lastError_ = "protocol_mismatch";
    phase_ = Phase::kFinished;
    return;
  }
  if (model != kHardwareModel && model != kOtaManifestModel) {
    Serial.println(F("[espnow_ota] model_mismatch"));
    lastError_ = "model_mismatch";
    phase_ = Phase::kFinished;
    return;
  }
  const String version = jsonExtractString(manifest, "latest", "");
  // The "firmware" object's, not the first in the document: the "factory"
  // block has its own url / sha256 / size (OtaManifest.h).
  String url;
  String sha256;
  long sizeLong = 0;
  otaManifestFirmware(manifest, url, sha256, sizeLong);
  if (version.isEmpty() || url.isEmpty() || sha256.length() != 64 || sizeLong <= 0) {
    Serial.println(F("[espnow_ota] manifest_missing_fields"));
    lastError_ = "manifest_missing_fields";
    phase_ = Phase::kFinished;
    return;
  }
  pendingChangelogUrl_ = jsonExtractString(manifest, "changelog_url", "");
  // What the manifest offers, reported even when it is not newer -- as
  // OtaManager does over WiFi. Leaving these empty made a Direct-mode check
  // look like it found nothing ("current", version "-") rather than "you are
  // on the latest". Only updateAvailable_ starts a relay.
  pendingVersion_ = version;
  pendingUrl_ = url;
  if (compareVersion(version, kFirmwareVersion) <= 0) {
    Serial.println(F("[espnow_ota] auto_ota_no_update"));
    updateAvailable_ = false;
    lastResult_ = "current";
    phase_ = Phase::kFinished;
    return;
  }
  pendingSha256_ = sha256;
  pendingSize_ = static_cast<size_t>(sizeLong);
  updateAvailable_ = true;
  Serial.print(F("[espnow_ota] update_available version="));
  Serial.println(pendingVersion_);
  if (!applyRequested_) {
    // check_update: report what's available and stop here. The caller
    // decides whether to follow up with apply_update.
    lastResult_ = "manifest_ready";
    phase_ = Phase::kFinished;
    return;
  }
  sendRelayStartRequest();
  phase_ = Phase::kAwaitingRelayStartReply;
  requestSentMs_ = millis();
  requestAttempts_ = 1;
}

void EspNowOtaReceiver::handleRelayStartReply(const String& payload) {
  bool ok = false;
  jsonExtractBool(payload, "ok", ok);
  if (!ok) {
    String err;
    jsonExtractString(payload, "error", err);
    Serial.print(F("[espnow_ota] ota_relay_start_failed error="));
    Serial.println(err);
    lastError_ = err.isEmpty() ? String("ota_relay_start_failed") : err;
    phase_ = Phase::kFinished;
    return;
  }
  long totalChunksLong = 0;
  jsonExtractInt(payload, "total_chunks", totalChunksLong);
  if (totalChunksLong <= 0) {
    Serial.println(F("[espnow_ota] relay_start_reply_malformed"));
    lastError_ = "relay_start_reply_malformed";
    phase_ = Phase::kFinished;
    return;
  }
  totalChunks_ = static_cast<uint16_t>(totalChunksLong);
  if (!Update.begin(pendingSize_)) {
    Serial.println(F("[espnow_ota] update_begin_failed"));
    lastError_ = "update_begin_failed";
    logFailure("update_begin_failed", LogLevel::Error);
    phase_ = Phase::kFinished;
    return;
  }
  mbedtls_sha256_init(&shaCtx_);
  mbedtls_sha256_starts(&shaCtx_, 0);
  nextExpectedChunk_ = 0;
  hasWrittenAnyChunk_ = false;
  lastRelayProgressMs_ = millis();
  phase_ = Phase::kRelaying;
  Serial.print(F("[espnow_ota] relay_starting total_chunks="));
  Serial.println(totalChunks_);
}

void EspNowOtaReceiver::handleOtaChunkFrame(const uint8_t* data, size_t len) {
  if (phase_ != Phase::kRelaying) return;

  OtaChunkHeader header;
  if (!parseOtaChunkHeader(data, len, &header)) return;  // malformed -- drop
  const uint8_t* chunkData = data + kOtaChunkSubHeaderLen;

  switch (classifyOtaChunk(header.chunkIndex, nextExpectedChunk_, hasWrittenAnyChunk_)) {
    case OtaChunkDecision::kDuplicateAckOnly:
      // Our ack for this (already-written) chunk was lost and the Hub
      // resent it. Only re-ack; re-calling Update.write() here would
      // append the same bytes a second time and corrupt the image.
      lastRelayProgressMs_ = millis();
      sendChunkAck(header.chunkIndex);
      return;
    case OtaChunkDecision::kIgnore:
      return;  // out of order/stale -- Hub's own resend/timeout recovers
    case OtaChunkDecision::kWrite:
      break;
  }

  if (Update.write(const_cast<uint8_t*>(chunkData), header.chunkLen) != header.chunkLen) {
    abortRelay("update_write_failed");
    return;
  }
  mbedtls_sha256_update(&shaCtx_, chunkData, header.chunkLen);
  hasWrittenAnyChunk_ = true;
  lastRelayProgressMs_ = millis();
  ++nextExpectedChunk_;
  sendChunkAck(header.chunkIndex);

  if (nextExpectedChunk_ >= totalChunks_) {
    finishRelay();
  }
}

void EspNowOtaReceiver::finishRelay() {
  uint8_t digest[32];
  mbedtls_sha256_finish(&shaCtx_, digest);
  mbedtls_sha256_free(&shaCtx_);
  char hex[65];
  for (uint8_t i = 0; i < 32; ++i) {
    snprintf(hex + (i * 2), 3, "%02x", digest[i]);
  }
  hex[64] = '\0';
  if (!pendingSha256_.equalsIgnoreCase(hex)) {
    Update.abort();
    Serial.println(F("[espnow_ota] sha256_mismatch"));
    lastError_ = "sha256_mismatch";
    logFailure("sha256_mismatch", LogLevel::Error);
    phase_ = Phase::kFinished;
    return;
  }
  if (!Update.end(true) || !Update.isFinished()) {
    Serial.println(F("[espnow_ota] update_end_failed"));
    lastError_ = "update_end_failed";
    logFailure("update_end_failed", LogLevel::Error);
    phase_ = Phase::kFinished;
    return;
  }
  Serial.println(F("[espnow_ota] update_applied restarting"));
  lastResult_ = "applied";
  phase_ = Phase::kFinished;
  delay(50);
  ESP.restart();
}

void EspNowOtaReceiver::abortRelay(const char* reason) {
  Update.abort();
  mbedtls_sha256_free(&shaCtx_);
  Serial.print(F("[espnow_ota] relay_aborted reason="));
  Serial.println(reason);
  lastError_ = reason;
  logFailure(reason, LogLevel::Error);
  phase_ = Phase::kFinished;
}

void EspNowOtaReceiver::logFailure(const char* reason, LogLevel level) {
  if (storage_ == nullptr) return;
  storage_->logTagged("ota", String(millis()) + " espnow_ota_failed reason=" + reason +
                                 " version=" + pendingVersion_,
                      level);
}

int EspNowOtaReceiver::compareVersion(const String& remote, const String& local) const {
  // Prerelease-aware (VersionCompare.h): a beta must not read as its release.
  return compareVersions(remote.c_str(), local.c_str());
}

}  // namespace nhos
