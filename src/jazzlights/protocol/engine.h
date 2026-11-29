#ifndef JL_PROTOCOL_ENGINE_H
#define JL_PROTOCOL_ENGINE_H

#include <list>
#include <optional>
#include <string>

#include "jazzlights/protocol/wire_types.h"
#include "jazzlights/util/config.h"
#include "jazzlights/util/time.h"
#include "jazzlights/util/types.h"

namespace jazzlights {

// This value was intentionally selected by brute-forcing all possible values that start with rings-rainbow followed by
// flame-heat and then sp-cloud, and then picking the one that will loop after the most iterations. This one loops after
// 118284 iterations, which is more than 13 days.
inline constexpr PatternBits kStartingPattern = 0x00b3db69;
inline constexpr PatternBits kStartingSecondPattern = 0x7d000629;

inline constexpr Microseconds kInputDuration = 10 * 60 * kMicrosecondsPerSecond;  // 10min.

// The clouds and the Xmas tree drop to this precedence while they play their default pattern (clouds and warm
// respectively), so that no one follows them. They use their base precedence while they play other patterns.
inline constexpr Precedence kDefaultPatternPrecedence = 1;
inline constexpr Precedence kCloudsBasePrecedence = 6000;
inline constexpr Precedence kCloudsDevBasePrecedence = 5800;
inline constexpr Precedence kXmasTreeBasePrecedence = 5000;
// The Xmas tree ignores originators below this while it plays its default pattern or has had recent user input. It's
// above every other device's precedence, such as the gauntlet's 5000 with its gain, so that only the clouds and a Core2
// in override mode control it.
inline constexpr Precedence kXmasTreeAdminPrecedence = 5500;
// The clouds ignore originators below this while they play their default pattern or have had recent user input, so
// that a Core2 in override mode controls them.
inline constexpr Precedence kCloudsAdminPrecedence = kDefaultOverridePrecedence;
// This keeps the Xmas tree in sync with the clouds whenever the clouds play patterns.
static_assert(kCloudsBasePrecedence >= kXmasTreeAdminPrecedence && kCloudsDevBasePrecedence >= kXmasTreeAdminPrecedence,
              "The Xmas tree needs to follow the clouds");
// This lets a Core2 in override mode control both the clouds and the Xmas tree.
static_assert(kDefaultOverridePrecedence >= kCloudsAdminPrecedence &&
                  kDefaultOverridePrecedence >= kXmasTreeAdminPrecedence,
              "A Core2 in override mode needs to control the clouds and the Xmas tree");

#if JL_IS_CONFIG(XMAS_TREE)
inline constexpr Precedence kAdminPrecedence = kXmasTreeAdminPrecedence;
#elif JL_IS_CONFIG(CLOUDS)
inline constexpr Precedence kAdminPrecedence = kCloudsAdminPrecedence;
#else   // XMAS_TREE || CLOUDS
inline constexpr Precedence kAdminPrecedence = 60000;
#endif  // XMAS_TREE || CLOUDS

inline constexpr Microseconds kOriginationTimeOverride = 6 * kMicrosecondsPerSecond;
inline constexpr Microseconds kOriginationTimeDiscard = 9 * kMicrosecondsPerSecond;

static_assert(kOriginationTimeOverride < kOriginationTimeDiscard,
              "Inverting these can lead to retracting an originator "
              "while disallowing picking a replacement.");
static_assert(kOriginationTimeDiscard < kEffectDuration,
              "Inverting these can lead to keeping an originator "
              "past the end of its intended next pattern.");

// Compares two (precedence, deviceId) pairs. Returns a negative number if left sorts before right, a positive number
// if it sorts after, and zero if they are equal.
int ComparePrecedence(Precedence leftPrecedence, const NetworkDeviceId& leftDeviceId, Precedence rightPrecedence,
                      const NetworkDeviceId& rightDeviceId);

// Patterns with lowest 4 bits set to zero are reserved.
constexpr bool PatternIsReserved(PatternBits pattern) { return (pattern & 0xF) == 0; }

PatternBits ComputeNextPattern(PatternBits pattern);
PatternBits ApplyPalette(PatternBits pattern, uint8_t palette);

Precedence GetPrecedenceGain(OptionalMicroseconds epochTime, Microseconds currentTime, Microseconds duration,
                             Precedence maxGain);
Precedence AddPrecedenceGain(Precedence startPrecedence, Precedence gain);

// ProtocolEngine implements the JazzLights synchronization protocol: leader election, the originator table, and the
// synchronized pattern rotation. It is a pure state machine that owns no transport and performs no rendering.
// Received messages are pushed in with HandleReceivedMessage() and the message to advertise is pulled out with
// GetMessageToSend(); the owner (Player) is responsible for all transport plumbing.
class ProtocolEngine {
 public:
  // Implemented by the renderer. Every call happens synchronously from within a ProtocolEngine method, and the
  // delegate must outlive the ProtocolEngine.
  class Delegate {
   public:
    virtual ~Delegate() = default;
    // Human-readable name for this pattern. Used in log lines only.
    virtual std::string PatternName(PatternBits pattern) const = 0;
    // The pattern this device must display whenever it is leading, or nullopt to use the regular rotation. Used by
    // the configs that pin a single pattern.
    virtual std::optional<PatternBits> ForcedLeadingPattern() const = 0;
    // The synchronized pattern changed or restarted: the renderer must begin the effect anew and must not rate-limit
    // its next write to the LEDs.
    virtual void OnPatternRestart() = 0;
    // A network update was accepted: the renderer must not rate-limit its next write to the LEDs.
    virtual void OnAcceptedUpdate() = 0;
    // Called right after a pattern change is logged, so the renderer can log an adjacent FPS report.
    virtual void LogFpsReport() = 0;
#if JL_IS_CONFIG(CREATURE)
    virtual bool IsPartying() const = 0;
    virtual uint32_t CreatureColor() const = 0;
    virtual void OnCreatureHeard(uint32_t creatureColor, Microseconds heardTime, int rssi, bool isPartying) = 0;
    virtual void OnOrreryHeard() = 0;
#endif  // CREATURE
  };

  class OrrerySceneIdWatcher {
   public:
    virtual ~OrrerySceneIdWatcher() = default;
    virtual void OnOrrerySceneId(std::optional<OrrerySceneId> orrerySceneId) = 0;
  };

#if JL_IS_CONFIG(ORRERY_LEADER)
  class OverriddenPatternWatcher {
   public:
    virtual ~OverriddenPatternWatcher() = default;
    virtual void OnOverriddenPattern(std::optional<PatternBits> pattern) = 0;
  };
#endif  // ORRERY_LEADER

  explicit ProtocolEngine(Delegate* delegate) : delegate_(delegate) {}

  // Disallow copy.
  ProtocolEngine(const ProtocolEngine&) = delete;
  ProtocolEngine& operator=(const ProtocolEngine&) = delete;

  // Sets up our local device ID. `localDeviceIdFromNetworks` is the device ID reported by the transports, or a
  // default-constructed NetworkDeviceId if none of them has one, in which case we generate one randomly.
  void SetupDeviceId(NetworkDeviceId localDeviceIdFromNetworks);
  // Whether any transport is connected. While false we do not advertise at all.
  void SetHasNetworks(bool hasNetworks) { hasNetworks_ = hasNetworks; }

  void HandleReceivedMessage(ProtocolMessage message, OptionalMicroseconds currentTimeOpt = std::nullopt);

  // Ages out originators, elects a leader, advances the synchronized pattern, and recomputes the message to
  // advertise. Called once per frame and after every user command.
  void CheckLeaderAndPattern(OptionalMicroseconds currentTimeOpt = std::nullopt);

  // Returns the message that should currently be advertised on every transport, or std::nullopt if there is nothing to
  // advertise. This does not consume the message: it returns whatever the last CheckLeaderAndPattern() computed.
  std::optional<ProtocolMessage> GetMessageToSend() const { return messageToSend_; }

  // Synchronized state, read by the renderer.
  PatternBits GetCurrentPattern() const { return currentPattern_; }
  PatternBits GetNextPattern() const { return nextPattern_; }
  Microseconds currentPatternStartTime() const { return currentPatternStartTime_; }
  bool isLooping() const { return loop_; }
  std::optional<uint8_t> forcedPalette() const { return forcedPalette_; }
  NetworkDeviceId localDeviceId() const { return localDeviceId_; }
  NetworkDeviceId currentLeader() const { return currentLeader_; }
  NetworkType following() const { return followedNextHopNetworkType_; }
  NetworkId followedNextHopNetworkId() const { return followedNextHopNetworkId_; }
  NumHops currentNumHops() const { return currentNumHops_; }
  Precedence basePrecedence() const { return basePrecedence_; }
  Precedence precedenceGain() const { return precedenceGain_; }
#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
  bool creatureIsFollowingNonCreature() const { return creatureIsFollowingNonCreature_; }
#endif  // CREATURE || ORRERY_PLANET

  // Play the next pattern in the rotation. Counts as user input, and runs CheckLeaderAndPattern() internally.
  void GoToNextPattern();
  // Jump to this pattern. Counts as user input, and runs CheckLeaderAndPattern() internally.
  void SetPattern(PatternBits pattern);
  void LoopOne();
  void StopLooping();
  // Sets the loop flag without touching the patterns. Only intended for startup configuration.
  void SetLooping(bool loop) { loop_ = loop; }
  // Pins both the current and next pattern and enables looping. Does not count as user input and does not run
  // CheckLeaderAndPattern(). Used for special modes and for startup pattern seeding.
  void SetPatternAndLoop(PatternBits pattern);
  // Leaves a pinned pattern and resumes the regular rotation.
  void ResumeRotation();
  // Sets the pattern we advertise whenever we lead, instead of the regular rotation, until the next call. The pattern
  // restarts every kEffectDuration like a loop, but unlike looping this doesn't make us ignore other originators: we
  // still follow any with better precedence, and go back to this pattern when we lead again. A new pattern takes effect
  // at the next CheckLeaderAndPattern(), and restarts right away if we're leading. With nullopt, the regular rotation
  // resumes after the current pattern. Used by the WLED usermod, see extras/docs/WLED.md.
  void SetLeadingPattern(std::optional<PatternBits> leadingPattern);
  std::optional<PatternBits> leadingPattern() const { return leadingPattern_; }
  // Counts as user input without changing the pattern. This adds the precedence gain, and, unless turned off with
  // SetUserInputKeepsLeading(), keeps us leading for kInputDuration.
  void RecordUserInput(OptionalMicroseconds currentTimeOpt = std::nullopt);
  // Whether recent user input makes us ignore every originator below kAdminPrecedence, so that we keep leading. On by
  // default. When off, user input only adds the precedence gain.
  void SetUserInputKeepsLeading(bool userInputKeepsLeading) { userInputKeepsLeading_ = userInputKeepsLeading; }
  // While set, we ignore every originator below kAdminPrecedence, so that we keep leading. Unlike looping, this doesn't
  // pin the pattern, so the rotation continues.
  void SetKeepLeading(bool keepLeading) { keepLeading_ = keepLeading; }
  // While set, we advertise this precedence instead of our base precedence plus any gain from user input.
  void SetPrecedenceOverride(std::optional<Precedence> precedenceOverride) { precedenceOverride_ = precedenceOverride; }
  void ForcePalette(uint8_t palette);
  void StopForcePalette();

  void SetBasePrecedence(Precedence basePrecedence) { basePrecedence_ = basePrecedence; }
  void SetPrecedenceGain(Precedence precedenceGain) { precedenceGain_ = precedenceGain; }
  // Returns whether anything actually changed, in which case the caller should re-advertise.
  bool UpdatePrecedence(Precedence basePrecedence, Precedence precedenceGain);
  void SetRandomizeLocalDeviceId(bool val) { randomizeLocalDeviceId_ = val; }

  void SetOrrerySceneIdToSend(std::optional<OrrerySceneId> orrerySceneIdToSend);
  void SetOrrerySceneIdWatcher(OrrerySceneIdWatcher* orrerySceneIdWatcher) {
    orrerySceneIdWatcher_ = orrerySceneIdWatcher;
  }
#if JL_IS_CONFIG(ORRERY_LEADER)
  void SetOverriddenPatternWatcher(OverriddenPatternWatcher* overriddenPatternWatcher) {
    overriddenPatternWatcher_ = overriddenPatternWatcher;
  }
#endif  // ORRERY_LEADER

#if JL_HOME_ASSISTANT_LIGHT
  void ClearUserInputTime() { lastUserInputTime_.reset(); }
  // Re-applies the forced palette to the current pattern and recomputes the next one.
  void ReapplyForcedPalette();
  // Advances the rotation. `extraAdvance` skips one extra pattern, used when leaving forced-clouds mode. Counts as
  // user input, and runs CheckLeaderAndPattern() internally.
  void CloudNext(bool extraAdvance);
#endif  // JL_HOME_ASSISTANT_LIGHT

 private:
  struct OriginatorEntry {
    NetworkDeviceId originator = NetworkDeviceId();
    Precedence precedence = 0;
    PatternBits currentPattern = 0;
    PatternBits nextPattern = 0;
    Microseconds currentPatternStartTime = 0;
    Microseconds lastOriginationTime = 0;
    NetworkDeviceId nextHopDevice = NetworkDeviceId();
    NetworkId nextHopNetworkId = 0;
    NetworkType nextHopNetworkType = NetworkType::kLeading;
    NumHops numHops = 0;
    bool retracted = false;
    int8_t patternStartTimeMovementCounter = 0;
  };

  Precedence GetLocalPrecedence(Microseconds currentTime);
  OriginatorEntry* GetOriginatorEntry(NetworkDeviceId originator);
  void UpdateOverriddenPatternWatcher(Precedence precedence);
  PatternBits EnforceForcedPalette(PatternBits pattern);
  void ComputeMessageToSend(NetworkDeviceId originator, Precedence precedence, Microseconds lastOriginationTime,
                            Microseconds currentTime);

  Delegate* const delegate_;  // Unowned.

  std::list<OriginatorEntry> originatorEntries_;

  bool loop_ = false;
  std::optional<uint8_t> forcedPalette_;
  std::optional<PatternBits> leadingPattern_;
  bool userInputKeepsLeading_ = true;
  bool keepLeading_ = false;
  std::optional<Precedence> precedenceOverride_;

  Microseconds currentPatternStartTime_ = TimeMicros();
  PatternBits currentPattern_ = EnforceForcedPalette(kStartingPattern);
  PatternBits nextPattern_ = EnforceForcedPalette(ComputeNextPattern(currentPattern_));

  bool hasNetworks_ = false;
  std::optional<ProtocolMessage> messageToSend_;

  OptionalMicroseconds lastUserInputTime_;
  Precedence basePrecedence_ = 0;
  Precedence precedenceGain_ = 0;
  bool randomizeLocalDeviceId_ = false;
  NetworkDeviceId localDeviceId_ = NetworkDeviceId();
  NetworkDeviceId currentLeader_ = NetworkDeviceId();
  NetworkId followedNextHopNetworkId_ = 0;
  NetworkType followedNextHopNetworkType_ = NetworkType::kLeading;
  NumHops currentNumHops_ = 0;

  std::optional<OrrerySceneId> orrerySceneIdToSend_;
  OptionalMicroseconds lastOrrerySceneIdSetTime_;
  OrrerySceneIdWatcher* orrerySceneIdWatcher_ = nullptr;  // Unowned.

#if JL_IS_CONFIG(CREATURE) || JL_IS_CONFIG(ORRERY_PLANET)
  bool creatureIsFollowingNonCreature_ = false;
#endif  // CREATURE || ORRERY_PLANET
#if JL_IS_CONFIG(ORRERY_LEADER)
  OverriddenPatternWatcher* overriddenPatternWatcher_ = nullptr;  // Unowned.
#endif                                                            // ORRERY_LEADER
};

}  // namespace jazzlights
#endif  // JL_PROTOCOL_ENGINE_H
