#include "jazzlights/protocol/engine.h"

#include <limits>

#include "jazzlights/util/instrumentation.h"
#include "jazzlights/util/log.h"
#include "jazzlights/util/pseudorandom.h"

#ifndef JL_PLAYER_LOG_MESSAGES
#define JL_PLAYER_LOG_MESSAGES 0
#endif  // JL_PLAYER_LOG_MESSAGES

#if JL_PLAYER_LOG_MESSAGES
#define jll_player_message(...) jll_info(__VA_ARGS__)
#else  // JL_PLAYER_LOG_MESSAGES
#define jll_player_message(...) jll_debug(__VA_ARGS__)
#endif  // JL_PLAYER_LOG_MESSAGES

namespace jazzlights {

int ComparePrecedence(Precedence leftPrecedence, const NetworkDeviceId& leftDeviceId, Precedence rightPrecedence,
                      const NetworkDeviceId& rightDeviceId) {
  if (leftPrecedence < rightPrecedence) {
    return -1;
  } else if (leftPrecedence > rightPrecedence) {
    return 1;
  }
  return leftDeviceId.Compare(rightDeviceId);
}

PatternBits ComputeNextPattern(PatternBits pattern) {
  static_assert(sizeof(PatternBits) == 4, "32bits");
  // This code is inspired by xorshift, amended to only require 32 bits of
  // state. This algorithm was informed by 10 minutes of Googling and a half
  // bottle of Malbec. It is guaranteed to produce numbers.
  pattern ^= pattern << 13;
  pattern ^= pattern >> 17;
  pattern ^= pattern << 5;
  pattern += 0x1337;
  // Apparently xorshift doesn't have great entropy in the lower bits, so let's
  // move those around just because we can.
  const uint8_t shiftOffset = (pattern / 16384) % 32;
  pattern = (pattern << shiftOffset) | (pattern >> (32 - shiftOffset));
  if (pattern == 0) { pattern = kStartingPattern; }
  while (PatternIsReserved(pattern)) {
    // Skip reserved patterns.
    pattern = ComputeNextPattern(pattern);
  }
  return pattern;
}

PatternBits ApplyPalette(PatternBits pattern, uint8_t palette) {
  // Avoid any reserved patterns.
  while (PatternIsReserved(pattern)) { pattern = ComputeNextPattern(pattern); }
  // Clear palette.
  pattern &= 0xFFFF1FFF;
  // Set palette.
  pattern |= palette << 13;
  return pattern;
}

Precedence GetPrecedenceGain(OptionalMicroseconds epochTime, Microseconds currentTime, Microseconds duration,
                             Precedence maxGain) {
  if (!epochTime) {
    return 0;
  } else if (currentTime < *epochTime) {
    return maxGain;
  } else if (currentTime - *epochTime > duration) {
    return 0;
  }
  const Microseconds timeDelta = currentTime - *epochTime;
  if (timeDelta < duration / 10) { return maxGain; }
  return static_cast<uint64_t>(duration - timeDelta) * maxGain / duration;
}

Precedence AddPrecedenceGain(Precedence startPrecedence, Precedence gain) {
  if (startPrecedence >= std::numeric_limits<Precedence>::max() - gain) {
    return std::numeric_limits<Precedence>::max();
  }
  return startPrecedence + gain;
}

void ProtocolEngine::SetupDeviceId(NetworkDeviceId localDeviceIdFromNetworks) {
  if (!randomizeLocalDeviceId_ && localDeviceIdFromNetworks != NetworkDeviceId()) {
    localDeviceId_ = localDeviceIdFromNetworks;
  }
  while (localDeviceId_ == NetworkDeviceId()) {
    // If no interfaces have a localDeviceId, generate one randomly.
    uint8_t deviceIdBytes[6] = {};
    UnpredictableRandom::GetBytes(&deviceIdBytes[0], sizeof(deviceIdBytes));
    localDeviceId_ = NetworkDeviceId(deviceIdBytes);
  }
  currentLeader_ = localDeviceId_;
}

bool ProtocolEngine::UpdatePrecedence(Precedence basePrecedence, Precedence precedenceGain) {
  if (basePrecedence == basePrecedence_ && precedenceGain == precedenceGain_) { return false; }
  basePrecedence_ = basePrecedence;
  precedenceGain_ = precedenceGain;
  jll_info("updating precedence to base %u gain %u", basePrecedence, precedenceGain);
  return true;
}

void ProtocolEngine::GoToNextPattern() {
  jll_info("next command received: switching from %s (%08x) to %s (%08x), currentLeader=" DEVICE_ID_FMT,
           delegate_->PatternName(currentPattern_).c_str(), currentPattern_,
           delegate_->PatternName(nextPattern_).c_str(), nextPattern_, DEVICE_ID_HEX(currentLeader_));
  Microseconds currentTime = TimeMicros();
  lastUserInputTime_ = currentTime;
  currentPatternStartTime_ = currentTime;
  if (loop_ && currentPattern_ == nextPattern_) {
    currentPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));
    nextPattern_ = currentPattern_;
  } else {
    currentPattern_ = nextPattern_;
    nextPattern_ = EnforceForcedPalette(ComputeNextPattern(nextPattern_));
  }
  CheckLeaderAndPattern(currentTime);
  jll_info("next command processed: now current %s (%08x) next %s (%08x), currentLeader=" DEVICE_ID_FMT,
           delegate_->PatternName(currentPattern_).c_str(), currentPattern_,
           delegate_->PatternName(nextPattern_).c_str(), nextPattern_, DEVICE_ID_HEX(currentLeader_));
}

void ProtocolEngine::SetPattern(PatternBits pattern) {
  jll_info("set pattern command received: switching from %s (%08x) to %s (%08x), currentLeader=" DEVICE_ID_FMT,
           delegate_->PatternName(currentPattern_).c_str(), currentPattern_, delegate_->PatternName(pattern).c_str(),
           pattern, DEVICE_ID_HEX(currentLeader_));
  Microseconds currentTime = TimeMicros();
  lastUserInputTime_ = currentTime;
  currentPatternStartTime_ = currentTime;
  currentPattern_ = pattern;
  if (loop_ && currentPattern_ == nextPattern_) {
    nextPattern_ = currentPattern_;
  } else {
    nextPattern_ = EnforceForcedPalette(ComputeNextPattern(pattern));
  }
  CheckLeaderAndPattern(currentTime);
  jll_info("set pattern command processed: now current %s (%08x) next %s (%08x), currentLeader=" DEVICE_ID_FMT,
           delegate_->PatternName(currentPattern_).c_str(), currentPattern_,
           delegate_->PatternName(nextPattern_).c_str(), nextPattern_, DEVICE_ID_HEX(currentLeader_));
}

void ProtocolEngine::LoopOne() {
  if (loop_) { return; }
  jll_info("Looping");
  loop_ = true;
  nextPattern_ = currentPattern_;
}

void ProtocolEngine::StopLooping() {
  if (!loop_) { return; }
  jll_info("Stopping loop");
  loop_ = false;
  nextPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));
}

void ProtocolEngine::SetPatternAndLoop(PatternBits pattern) {
  currentPattern_ = pattern;
  nextPattern_ = currentPattern_;
  loop_ = true;
}

void ProtocolEngine::ResumeRotation() {
  currentPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));
  nextPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));
}

void ProtocolEngine::SetLeadingPattern(std::optional<PatternBits> leadingPattern) {
  if (leadingPattern == leadingPattern_) { return; }
  if (!leadingPattern && nextPattern_ == *leadingPattern_ && !loop_) {
    // We were holding the leading pattern, so resume the rotation after the current pattern.
    nextPattern_ = EnforceForcedPalette(ComputeNextPattern(nextPattern_));
  }
  leadingPattern_ = leadingPattern;
}

void ProtocolEngine::RecordUserInput(OptionalMicroseconds currentTimeOpt) {
  lastUserInputTime_ = currentTimeOpt.value_or(TimeMicros());
}

void ProtocolEngine::ForcePalette(uint8_t palette) {
  jll_info("Forcing palette %u", palette);
  forcedPalette_ = palette;
  SetPattern(EnforceForcedPalette(currentPattern_));
}

void ProtocolEngine::StopForcePalette() {
  if (!forcedPalette_) { return; }
  jll_info("Stop forcing palette %u", *forcedPalette_);
  forcedPalette_.reset();
}

PatternBits ProtocolEngine::EnforceForcedPalette(PatternBits pattern) {
  if (forcedPalette_) { pattern = ApplyPalette(pattern, *forcedPalette_); }
  return pattern;
}

#if JL_HOME_ASSISTANT_LIGHT
void ProtocolEngine::ReapplyForcedPalette() {
  currentPattern_ = EnforceForcedPalette(currentPattern_);
  nextPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));
}

void ProtocolEngine::CloudNext(bool extraAdvance) {
  Microseconds currentTime = TimeMicros();
  lastUserInputTime_ = currentTime;
  if (extraAdvance) {
    currentPattern_ = nextPattern_;
    nextPattern_ = EnforceForcedPalette(ComputeNextPattern(nextPattern_));
  }
  currentPattern_ = nextPattern_;
  nextPattern_ = EnforceForcedPalette(ComputeNextPattern(nextPattern_));
  CheckLeaderAndPattern(currentTime);
  jll_info("next command processed: now current %s (%08x) next %s (%08x), currentLeader=" DEVICE_ID_FMT,
           delegate_->PatternName(currentPattern_).c_str(), currentPattern_,
           delegate_->PatternName(nextPattern_).c_str(), nextPattern_, DEVICE_ID_HEX(currentLeader_));
}
#endif  // JL_HOME_ASSISTANT_LIGHT

void ProtocolEngine::UpdateOverriddenPatternWatcher(Precedence precedence) {
#if JL_IS_CONFIG(ORRERY_LEADER)
  if (overriddenPatternWatcher_ != nullptr) {
    if (precedence >= kDefaultOverridePrecedence) {
      overriddenPatternWatcher_->OnOverriddenPattern(currentPattern_);
    } else {
      overriddenPatternWatcher_->OnOverriddenPattern(std::nullopt);
    }
  }
#else   // JL_IS_CONFIG(ORRERY_LEADER)
  (void)precedence;
#endif  // JL_IS_CONFIG(ORRERY_LEADER)
}

Precedence ProtocolEngine::GetLocalPrecedence(Microseconds currentTime) {
  if (precedenceOverride_) { return *precedenceOverride_; }
  return AddPrecedenceGain(basePrecedence_,
                           GetPrecedenceGain(lastUserInputTime_, currentTime, kInputDuration, precedenceGain_));
}

ProtocolEngine::OriginatorEntry* ProtocolEngine::GetOriginatorEntry(NetworkDeviceId originator) {
  OriginatorEntry* entry = nullptr;
  for (OriginatorEntry& e : originatorEntries_) {
    if (e.originator == originator) { return &e; }
  }
  return entry;
}

void ProtocolEngine::SetOrrerySceneIdToSend(std::optional<OrrerySceneId> orrerySceneIdToSend) {
  orrerySceneIdToSend_ = orrerySceneIdToSend;
  if (orrerySceneIdToSend_) {
    lastOrrerySceneIdSetTime_ = TimeMicros();
    jll_info("Start sending orrery scene ID %d", static_cast<int>(*orrerySceneIdToSend_));
  } else {
    lastOrrerySceneIdSetTime_.reset();
  }
}

void ProtocolEngine::CheckLeaderAndPattern(OptionalMicroseconds currentTimeOpt) {
  Microseconds currentTime = currentTimeOpt.value_or(TimeMicros());
  // Remove elements that have aged out.
  originatorEntries_.remove_if([currentTime](const OriginatorEntry& e) {
    if (currentTime > e.lastOriginationTime + kOriginationTimeDiscard) {
      jll_info("Removing " DEVICE_ID_FMT ".p%u entry due to origination time", DEVICE_ID_HEX(e.originator),
               e.precedence);
      return true;
    }
    if (currentTime > e.currentPatternStartTime + 2 * kEffectDuration) {
      jll_info("Removing " DEVICE_ID_FMT ".p%u entry due to effect duration", DEVICE_ID_HEX(e.originator),
               e.precedence);
      return true;
    }
    return false;
  });
  Precedence precedence = GetLocalPrecedence(currentTime);
  NetworkDeviceId originator = localDeviceId_;
  const OriginatorEntry* entry = nullptr;
  const bool hadRecentUserInput = userInputKeepsLeading_ && lastUserInputTime_ && *lastUserInputTime_ <= currentTime &&
                                  currentTime - *lastUserInputTime_ < kInputDuration;
  for (const OriginatorEntry& e : originatorEntries_) {
#if !JL_IS_CONFIG(CREATURE) && !JL_IS_CONFIG(ORRERY_PLANET)
    // Keep ourselves as leader if there was recent user button input, if we are looping, or if we were asked to, unless
    // the originator has admin-level precedence.
    if ((hadRecentUserInput || loop_ || keepLeading_) && e.precedence < kAdminPrecedence) { continue; }
#endif  // CREATURE
    if (e.retracted) {
      jll_debug("ignoring " DEVICE_ID_FMT " due to retracted", DEVICE_ID_HEX(e.originator));
      continue;
    }
    if (currentTime > e.lastOriginationTime + kOriginationTimeDiscard) {
      jll_debug("ignoring " DEVICE_ID_FMT " due to origination time", DEVICE_ID_HEX(e.originator));
      continue;
    }
    if (currentTime > e.currentPatternStartTime + 2 * kEffectDuration) {
      jll_debug("ignoring " DEVICE_ID_FMT " due to effect duration", DEVICE_ID_HEX(e.originator));
      continue;
    }
    if (ComparePrecedence(e.precedence, e.originator, precedence, originator) <= 0) {
      jll_debug("ignoring " DEVICE_ID_FMT ".p%u due to better " DEVICE_ID_FMT ".p%u", DEVICE_ID_HEX(e.originator),
                e.precedence, DEVICE_ID_HEX(originator), precedence);
      continue;
    }
    precedence = e.precedence;
    originator = e.originator;
    entry = &e;
  }
#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
  (void)hadRecentUserInput;
#endif  // CREATURE || ORRERY_PLANET

  if (currentLeader_ != originator) {
    jll_protocol_info("Switching leader from " DEVICE_ID_FMT " to " DEVICE_ID_FMT, DEVICE_ID_HEX(currentLeader_),
                      DEVICE_ID_HEX(originator));
    currentLeader_ = originator;
    UpdateOverriddenPatternWatcher(precedence);
  }

  Microseconds lastOriginationTime;
  if (entry != nullptr) {
    // Update our state based on entry from leader.
#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
    // Creatures only follow non-creatures if they have override enabled.
    const bool newCreatureIsFollowingNonCreature = precedence >= OverridePrecedence();
    if (creatureIsFollowingNonCreature_ != newCreatureIsFollowingNonCreature) {
      jll_info("now %s because " DEVICE_ID_FMT " has precedence %u %s override limit %u",
               (creatureIsFollowingNonCreature_ ? "creatureFollowing" : "creatureIgnoring"), DEVICE_ID_HEX(originator),
               precedence, (creatureIsFollowingNonCreature_ ? "below" : "above"), OverridePrecedence());
    }
    creatureIsFollowingNonCreature_ = newCreatureIsFollowingNonCreature;
#endif  // CREATURE
    nextPattern_ = entry->nextPattern;
    currentPatternStartTime_ = entry->currentPatternStartTime;
    followedNextHopNetworkId_ = entry->nextHopNetworkId;
    followedNextHopNetworkType_ = entry->nextHopNetworkType;
    currentNumHops_ = entry->numHops;
    lastOriginationTime = entry->lastOriginationTime;
    if (currentPattern_ != entry->currentPattern) {
      currentPattern_ = entry->currentPattern;
      jll_protocol_info("Following " DEVICE_ID_FMT ".p%u nh=%u %s new currentPattern %s (%08x)%s",
                        DEVICE_ID_HEX(originator), precedence, currentNumHops_,
                        NetworkTypeToString(followedNextHopNetworkType_),
                        delegate_->PatternName(currentPattern_).c_str(), currentPattern_,
#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
                        (creatureIsFollowingNonCreature_ ? " creatureFollowing" : " creatureIgnoring")
#else   // CREATURE
                        ""
#endif  // CREATURE
      );
      delegate_->LogFpsReport();
      delegate_->OnPatternRestart();
      UpdateOverriddenPatternWatcher(precedence);
    }
  } else {
    // We are currently leading.
#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
    if (creatureIsFollowingNonCreature_) { jll_info("now creatureIgnoring because we are leading"); }
    creatureIsFollowingNonCreature_ = false;
#endif  // CREATURE || ORRERY_PLANET
    const std::optional<PatternBits> forcedLeadingPattern = delegate_->ForcedLeadingPattern();
    if (forcedLeadingPattern) {
      currentPattern_ = *forcedLeadingPattern;
      nextPattern_ = currentPattern_;
      loop_ = true;
    } else if (leadingPattern_) {
      if (currentPattern_ != *leadingPattern_) {
        currentPattern_ = *leadingPattern_;
        currentPatternStartTime_ = currentTime;
        jll_protocol_info("We (" DEVICE_ID_FMT ".p%u) are leading, switching to leading pattern %s (%08x)",
                          DEVICE_ID_HEX(localDeviceId_), precedence, delegate_->PatternName(currentPattern_).c_str(),
                          currentPattern_);
        delegate_->LogFpsReport();
        delegate_->OnPatternRestart();
      }
      nextPattern_ = currentPattern_;
    }
    followedNextHopNetworkId_ = 0;
    followedNextHopNetworkType_ = NetworkType::kLeading;
    currentNumHops_ = 0;
    lastOriginationTime = currentTime;
    while (currentTime - currentPatternStartTime_ > kEffectDuration) {
      currentPatternStartTime_ += kEffectDuration;
      if (loop_ || leadingPattern_) {
        nextPattern_ = currentPattern_;
      } else {
        currentPattern_ = nextPattern_;
        nextPattern_ = EnforceForcedPalette(ComputeNextPattern(nextPattern_));
      }
      jll_protocol_info("We (" DEVICE_ID_FMT ".p%u) are leading, new currentPattern %s (%08x)",
                        DEVICE_ID_HEX(localDeviceId_), precedence, delegate_->PatternName(currentPattern_).c_str(),
                        currentPattern_);
      delegate_->LogFpsReport();
      delegate_->OnPatternRestart();
    }
  }

  if (!hasNetworks_) {
    jll_debug("not setting messageToSend without networks");
    messageToSend_.reset();
    return;
  }
  ComputeMessageToSend(originator, precedence, lastOriginationTime, currentTime);
}

void ProtocolEngine::ComputeMessageToSend(NetworkDeviceId originator, Precedence precedence,
                                          Microseconds lastOriginationTime, Microseconds currentTime) {
  messageToSend_ = ProtocolMessage();
  messageToSend_->originator = originator;
  messageToSend_->sender = localDeviceId_;
  messageToSend_->currentPattern = currentPattern_;
  messageToSend_->nextPattern = nextPattern_;
  messageToSend_->currentPatternStartTime = currentPatternStartTime_;
  messageToSend_->precedence = precedence;
  messageToSend_->lastOriginationTime = lastOriginationTime;
  messageToSend_->numHops = currentNumHops_;
  messageToSend_->receiptNetworkId = followedNextHopNetworkId_;
  messageToSend_->receiptNetworkType = followedNextHopNetworkType_;
#if JL_IS_CONFIG(CREATURE)
  messageToSend_->isCreature = true;
  messageToSend_->isPartying = delegate_->IsPartying();
  messageToSend_->creatureColor = delegate_->CreatureColor();
#endif  // CREATURE
  if (orrerySceneIdToSend_) {
#if JL_IS_CONFIG(ORRERY_LEADER)
    messageToSend_->orrerySceneId = orrerySceneIdToSend_;
    (void)currentTime;
#else   // ORRERY_LEADER
    static constexpr Microseconds kOrrerySceneMaxSendDuration = 59 * kMicrosecondsPerSecond;
    if (!lastOrrerySceneIdSetTime_ || currentTime - *lastOrrerySceneIdSetTime_ > kOrrerySceneMaxSendDuration) {
      jll_info("No longer sending orrery scene ID %d", static_cast<int>(*orrerySceneIdToSend_));
      orrerySceneIdToSend_ = std::nullopt;
    } else {
      jll_info("Sending orrery scene ID %d", static_cast<int>(*orrerySceneIdToSend_));
      messageToSend_->orrerySceneId = orrerySceneIdToSend_;
    }
#endif  // ORRERY_LEADER
  }
}

void ProtocolEngine::HandleReceivedMessage(ProtocolMessage message, OptionalMicroseconds currentTimeOpt) {
  Microseconds currentTime = currentTimeOpt.value_or(TimeMicros());
#if JL_IS_CONFIG(CREATURE)
  if (message.isCreature) {
    jll_info("creature recv %s", NetworkMessageToString(message).c_str());
    delegate_->OnCreatureHeard(message.creatureColor, message.receiptTime.value_or(currentTime), message.receiptRssi,
                               message.isPartying);
  }
  if (message.orrerySceneId) { delegate_->OnOrreryHeard(); }
#endif  // CREATURE
  jll_player_message("handleReceivedMessage %s", NetworkMessageToString(message).c_str());
  if (message.sender == localDeviceId_) {
    jll_debug("Ignoring received message that we sent %s", NetworkMessageToString(message).c_str());
    return;
  }
  if (message.originator == localDeviceId_) {
    jll_debug("Ignoring received message that we originated %s", NetworkMessageToString(message).c_str());
    return;
  }
  if (orrerySceneIdWatcher_ != nullptr) { orrerySceneIdWatcher_->OnOrrerySceneId(message.orrerySceneId); }
  if (message.numHops == std::numeric_limits<NumHops>::max()) {
    // This avoids overflow when incrementing below.
    jll_protocol_info("Ignoring received message with high numHops %s", NetworkMessageToString(message).c_str());
    return;
  }
  NumHops receiptNumHops = message.numHops + 1;
  if (currentTime > message.lastOriginationTime + kOriginationTimeDiscard) {
    jll_protocol_info("Ignoring received message due to origination time %s", NetworkMessageToString(message).c_str());
    return;
  }
  if (currentTime > message.currentPatternStartTime + 2 * kEffectDuration) {
    jll_protocol_info("Ignoring received message due to effect duration %s", NetworkMessageToString(message).c_str());
    return;
  }
  OriginatorEntry* entry = GetOriginatorEntry(message.originator);
  if (entry == nullptr) {
    originatorEntries_.push_back(OriginatorEntry());
    entry = &originatorEntries_.back();
    entry->originator = message.originator;
    entry->precedence = message.precedence;
    entry->currentPattern = message.currentPattern;
    entry->nextPattern = message.nextPattern;
    entry->currentPatternStartTime = message.currentPatternStartTime;
    entry->lastOriginationTime = message.lastOriginationTime;
    entry->nextHopDevice = message.sender;
    entry->nextHopNetworkId = message.receiptNetworkId;
    entry->nextHopNetworkType = message.receiptNetworkType;
    entry->numHops = receiptNumHops;
    entry->retracted = false;
    entry->patternStartTimeMovementCounter = 0;
    jll_protocol_info("Adding " DEVICE_ID_FMT ".p%u entry via " DEVICE_ID_FMT
                      ".%s"
                      " nh %u ot %lldms current %s (%08x) next %s (%08x) elapsed %lldms",
                      DEVICE_ID_HEX(entry->originator), entry->precedence, DEVICE_ID_HEX(entry->nextHopDevice),
                      NetworkTypeToString(entry->nextHopNetworkType), entry->numHops,
                      MsSinceForLogs(entry->lastOriginationTime, currentTime),
                      delegate_->PatternName(entry->currentPattern).c_str(), entry->currentPattern,
                      delegate_->PatternName(entry->nextPattern).c_str(), entry->nextPattern,
                      MsSinceForLogs(entry->currentPatternStartTime, currentTime));
  } else {
    // The concept behind this is that we build a tree rooted at each originator
    // using a variant of the Bellman-Ford algorithm. We then only ever listen
    // to our next hop on the way to the originator to avoid oscillating between
    // neighbors. To avoid loops in this tree, we ignore any update that has same
    // or more hops than our currently saved one. To allow us to recover from
    // situations where the originator has moved further away in the network, we
    // accept those updates if they're more recent by kOriginationTimeOverride
    // than what we've seen so far. This is based on the theoretical points made
    // in Section 2 of RFC 8966 - we can say that while much simpler and less
    // powerful, this is inspired by the Babel Routing Protocol.
    if (entry->nextHopDevice != message.sender || entry->nextHopNetworkId != message.receiptNetworkId) {
      bool changeNextHop = false;
      if (receiptNumHops < entry->numHops) {
        jll_protocol_info("Switching " DEVICE_ID_FMT ".p%u entry via " DEVICE_ID_FMT
                          ".%s "
                          "nh %u ot %lldms to better nextHop " DEVICE_ID_FMT ".%s nh %u ot %lldms due to nextHops",
                          DEVICE_ID_HEX(entry->originator), entry->precedence, DEVICE_ID_HEX(entry->nextHopDevice),
                          NetworkTypeToString(entry->nextHopNetworkType), entry->numHops,
                          MsSinceForLogs(entry->lastOriginationTime, currentTime), DEVICE_ID_HEX(message.sender),
                          NetworkTypeToString(message.receiptNetworkType), receiptNumHops,
                          MsSinceForLogs(message.lastOriginationTime, currentTime));
        changeNextHop = true;
      } else if (message.lastOriginationTime > entry->lastOriginationTime + kOriginationTimeOverride) {
        jll_protocol_info("Switching " DEVICE_ID_FMT ".p%u entry via " DEVICE_ID_FMT
                          ".%s "
                          "nh %u ot %lldms to better nextHop " DEVICE_ID_FMT
                          ".%s nh %u ot %lldms due to originationTime",
                          DEVICE_ID_HEX(entry->originator), entry->precedence, DEVICE_ID_HEX(entry->nextHopDevice),
                          NetworkTypeToString(entry->nextHopNetworkType), entry->numHops,
                          MsSinceForLogs(entry->lastOriginationTime, currentTime), DEVICE_ID_HEX(message.sender),
                          NetworkTypeToString(message.receiptNetworkType), receiptNumHops,
                          MsSinceForLogs(message.lastOriginationTime, currentTime));
        changeNextHop = true;
      }
      if (changeNextHop) {
        entry->nextHopDevice = message.sender;
        entry->nextHopNetworkId = message.receiptNetworkId;
        entry->nextHopNetworkType = message.receiptNetworkType;
        entry->numHops = receiptNumHops;
      }
    }

    if (entry->nextHopDevice == message.sender && entry->nextHopNetworkId == message.receiptNetworkId) {
      bool shouldUpdateStartTime = false;
      std::string changes;
      if (entry->precedence != message.precedence) {
        AppendPrintf(&changes, ", precedence %u to %u", entry->precedence, message.precedence);
      }
      if (entry->currentPattern != message.currentPattern) {
        shouldUpdateStartTime = true;
        AppendPrintf(&changes, ", currentPattern %s to %s", delegate_->PatternName(entry->currentPattern).c_str(),
                     delegate_->PatternName(message.currentPattern).c_str());
      }
      if (entry->nextPattern != message.nextPattern) {
        shouldUpdateStartTime = true;
        AppendPrintf(&changes, ", nextPattern %s to %s", delegate_->PatternName(entry->nextPattern).c_str(),
                     delegate_->PatternName(message.nextPattern).c_str());
      }
      // Debounce incoming updates to currentPatternStartTime to avoid visual jitter in the presence
      // of network jitter.
      static constexpr Microseconds kPatternStartTimeDeltaMin = 100 * kMicrosecondsPerMillisecond;
      static constexpr Microseconds kPatternStartTimeDeltaMax = 500 * kMicrosecondsPerMillisecond;
      static constexpr int8_t kPatternStartTimeMovementThreshold = 5;
      if (entry->currentPatternStartTime > message.currentPatternStartTime) {
        const Microseconds timeDelta = entry->currentPatternStartTime - message.currentPatternStartTime;
        const long long timeDeltaMs = MsForLogs(timeDelta);
        if (shouldUpdateStartTime || timeDelta >= kPatternStartTimeDeltaMax) {
          AppendPrintf(&changes, ", elapsedTime -= %lld", timeDeltaMs);
          shouldUpdateStartTime = true;
        } else if (timeDelta < kPatternStartTimeDeltaMin) {
          if (IsDebugLoggingEnabled()) { AppendPrintf(&changes, ", elapsedTime !-= %lld", timeDeltaMs); }
          entry->patternStartTimeMovementCounter = 0;
        } else {
          if (entry->patternStartTimeMovementCounter <= 1) {
            entry->patternStartTimeMovementCounter--;
            if (entry->patternStartTimeMovementCounter <= -kPatternStartTimeMovementThreshold) {
              AppendPrintf(&changes, ", elapsedTime -= %lld", timeDeltaMs);
              shouldUpdateStartTime = true;
            } else {
              if (IsDebugLoggingEnabled()) {
                AppendPrintf(&changes, ", elapsedTime ~-= %lld (movement %d)", timeDeltaMs,
                             static_cast<int>(-entry->patternStartTimeMovementCounter));
              }
            }
          } else {
            entry->patternStartTimeMovementCounter = 0;
            if (IsDebugLoggingEnabled()) { AppendPrintf(&changes, ", elapsedTime ~-= %lld (flip)", timeDeltaMs); }
          }
        }
      } else if (entry->currentPatternStartTime < message.currentPatternStartTime) {
        const Microseconds timeDelta = message.currentPatternStartTime - entry->currentPatternStartTime;
        const long long timeDeltaMs = MsForLogs(timeDelta);
        if (timeDelta > kEffectDuration - kEffectDuration / 10 && entry->originator == currentLeader_) {
          delegate_->OnPatternRestart();
        }
        if (shouldUpdateStartTime || timeDelta >= kPatternStartTimeDeltaMax) {
          AppendPrintf(&changes, ", elapsedTime += %lld", timeDeltaMs);
          if (entry->currentPattern == message.currentPattern && timeDelta >= kEffectDuration / 2) {
            AppendPrintf(&changes, " (keeping currentPattern %s)",
                         delegate_->PatternName(entry->currentPattern).c_str());
          }
          shouldUpdateStartTime = true;
        } else if (timeDelta < kPatternStartTimeDeltaMin) {
          if (IsDebugLoggingEnabled()) { AppendPrintf(&changes, ", elapsedTime !+= %lld", timeDeltaMs); }
          entry->patternStartTimeMovementCounter = 0;
        } else {
          if (entry->patternStartTimeMovementCounter >= -1) {
            entry->patternStartTimeMovementCounter++;
            if (entry->patternStartTimeMovementCounter >= kPatternStartTimeMovementThreshold) {
              AppendPrintf(&changes, ", elapsedTime += %lld", timeDeltaMs);
              shouldUpdateStartTime = true;
            } else {
              if (IsDebugLoggingEnabled()) {
                AppendPrintf(&changes, ", elapsedTime ~+= %lld (movement %d)", timeDeltaMs,
                             static_cast<int>(entry->patternStartTimeMovementCounter));
              }
            }
          } else {
            entry->patternStartTimeMovementCounter = 0;
            if (IsDebugLoggingEnabled()) { AppendPrintf(&changes, ", elapsedTime ~+= %lld (flip)", timeDeltaMs); }
          }
        }
      }
      if (entry->lastOriginationTime > message.lastOriginationTime) {
        AppendPrintf(&changes, ", originationTime -= %lld",
                     MsSinceForLogs(message.lastOriginationTime, entry->lastOriginationTime));
      }  // Do not log increases to origination time since all originated messages cause it.
      if (entry->retracted) { changes += ", unretracted"; }
      entry->precedence = message.precedence;
      entry->currentPattern = message.currentPattern;
      entry->nextPattern = message.nextPattern;
      entry->lastOriginationTime = message.lastOriginationTime;
      entry->retracted = false;
      if (shouldUpdateStartTime) {
        entry->currentPatternStartTime = message.currentPatternStartTime;
        entry->patternStartTimeMovementCounter = 0;
      }
      if (!changes.empty()) {
        const bool followedUpdate = entry->originator == currentLeader_;
        jll_protocol_info("Accepting %s update from " DEVICE_ID_FMT ".p%u via " DEVICE_ID_FMT ".%s%s%s",
                          (followedUpdate ? "followed" : "ignored"), DEVICE_ID_HEX(entry->originator),
                          entry->precedence, DEVICE_ID_HEX(entry->nextHopDevice),
                          NetworkTypeToString(entry->nextHopNetworkType), changes.c_str(),
                          message.receiptDetails.c_str());
        if (followedUpdate) { PrintInstrumentationInfo(); }
      }
      UpdateOverriddenPatternWatcher(entry->precedence);
    } else {
      jll_debug("Rejecting %s update from " DEVICE_ID_FMT ".p%u via " DEVICE_ID_FMT
                ".%s because we are following " DEVICE_ID_FMT ".%s",
                (entry->originator == currentLeader_ ? "followed" : "ignored"), DEVICE_ID_HEX(entry->originator),
                entry->precedence, DEVICE_ID_HEX(message.sender), NetworkTypeToString(message.receiptNetworkType),
                DEVICE_ID_HEX(entry->nextHopDevice), NetworkTypeToString(entry->nextHopNetworkType));
    }
  }
  // If this sender is following another originator from what we previously heard,
  // retract any previous entries from them.
  for (OriginatorEntry& e : originatorEntries_) {
    if (e.nextHopDevice == message.sender && e.nextHopNetworkId == message.receiptNetworkId &&
        e.originator != message.originator && !e.retracted) {
      e.retracted = true;
      jll_protocol_info("Retracting entry for originator " DEVICE_ID_FMT
                        ".p%u"
                        " due to abandonment from " DEVICE_ID_FMT
                        ".%s"
                        " in favor of " DEVICE_ID_FMT ".p%u",
                        DEVICE_ID_HEX(e.originator), e.precedence, DEVICE_ID_HEX(message.sender),
                        NetworkTypeToString(message.receiptNetworkType), DEVICE_ID_HEX(message.originator),
                        message.precedence);
    }
  }

  delegate_->OnAcceptedUpdate();
}

}  // namespace jazzlights
