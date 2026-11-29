// Copyright (c) 2026 Hapbeat. MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Common/UdpSocketReceiver.h"         // FUdpSocketReceiver + FArrayReaderPtr typedef
#include "Engine/TimerHandle.h"               // FTimerHandle (held by the pending-send record below)
#include "HAL/CriticalSection.h"              // FCriticalSection (SeqLock — shared with the stream thread)
#include "HapbeatNetInterfaces.h"             // FHapbeatBroadcastRoute (held by value in a TArray below)
#include "HapbeatStreamLease.h"               // per-endpoint stream class / lease state (stream session v2)
#include "Interfaces/IPv4/IPv4Endpoint.h"     // FIPv4Endpoint
#include "Subsystems/GameInstanceSubsystem.h"
#include "UObject/ObjectKey.h"                  // TObjectKey (clip PCM cache / preloaded event maps)
#include "HapbeatSubsystem.generated.h"

class FSocket;
class FInternetAddr;
class FHapbeatStreamRunnable;
class FHapbeatStreamWorker;
class UHapbeatClip;
class UHapbeatEventMap;
class UHapbeatStreamPlayback;
class FHapbeatStreamSubsystemRoutingTest;
struct FHapbeatEventEntry;
class FHapbeatStreamLegacyFallbackSubsystemTest;
class FHapbeatStreamReacquireOwnershipTest;
class FHapbeatStreamIdentityUpdateDiscoveryTest;
class FHapbeatStreamWorkerSessionTest;
class FHapbeatClipPreloadCacheTest;
struct FHapbeatStreamGainMirror;

/** What a deferred (haptic-delay) send does once its timer fires. See FHapbeatPendingSend. */
enum class EHapbeatPendingKind : uint8
{
	/** Command entry: Play(EventId, Gain, Target, Pan). */
	PlayCommand,
	/** Command entry: Stop(EventId, Target). */
	StopCommand,
	/** Stream Clip entry: start the session on the handle already handed to the caller. */
	StartStream,
	/** Stream Clip entry: StopStream() (every source on every endpoint session). */
	StopStream,
};

/**
 * One send held back by the haptic delay (UHapbeatConfig::HapticDelaySeconds +
 * FHapbeatEventEntry::DelayOffsetSeconds). Created by PlayEntry / StopEntry and
 * consumed by UHapbeatSubsystem::FirePendingSend.
 *
 * A USTRUCT purely so the Clip / Playback pointers are GC-visible: a Stream Clip
 * entry hands its handle back to the caller IMMEDIATELY (the PlayEntry return
 * contract cannot wait out the delay), so both that handle and the clip it will
 * stream must stay alive across the delay even though nothing else references
 * them yet.
 */
USTRUCT()
struct HAPBEATSDK_API FHapbeatPendingSend
{
	GENERATED_BODY()

	/** The clip to stream (StartStream only). Rooted here for the length of the delay. */
	UPROPERTY()
	TObjectPtr<UHapbeatClip> Clip = nullptr;

	/** The handle already returned to the caller (StartStream only). Rooted here until the session starts. */
	UPROPERTY()
	TObjectPtr<UHapbeatStreamPlayback> Playback = nullptr;

	EHapbeatPendingKind Kind = EHapbeatPendingKind::PlayCommand;

	/** Command payload. Target stays UNRESOLVED here: the address override is applied at fire time (Play/Stop), matching Unity. */
	FString EventId;
	FString Target;
	float Gain = 1.0f;
	/**
	 * PlayCommand only: the pan asked for at call time, carried to the wire when
	 * the timer fires. StartStream needs no equivalent -- its pan already sits on
	 * the handle in Playback (the caller holds that handle during the delay).
	 */
	float Pan = 0.0f;
	bool bLoop = false;

	/** The timer this record is waiting on, so Deinitialize can cancel it. */
	FTimerHandle Handle;
};

/** Raised on the game thread when the device set goes 0 -> positive (liveness, not socket-open). */
DECLARE_DYNAMIC_MULTICAST_DELEGATE(FHapbeatOnConnected);
/** Raised on the game thread when the device set goes positive -> 0. */
DECLARE_DYNAMIC_MULTICAST_DELEGATE(FHapbeatOnDisconnected);
/** Raised on the game thread when a device returns an ERROR (0xFF) packet. */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FHapbeatOnError, const FString&, Message);
/** Raised on the game thread for every PONG. RttUs is microseconds; the string fields are empty for bridge-form PONGs. */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_FiveParams(FHapbeatOnPong, const FString&, Endpoint, int64, RttUs, const FString&, DeviceName, const FString&, Address, const FString&, Firmware);

/**
 * Hapbeat game-instance subsystem — the level-1 "fire" surface, callable from
 * C++ and Blueprint. Sends Layer 1 commands over Wi-Fi UDP broadcast and
 * receives PONG / ERROR replies on the same bound socket.
 *
 * Firing an authored haptic goes through the "Play Event (Hapbeat)" node
 * (UHapbeatBlueprintLibrary), which lands on PlayEntry below; C++ may call
 * either. Play(event id, gain) stays available for the rare call site that
 * deliberately bypasses the Event Map.
 *
 * The fire side stays orthogonal to event tuning (default gains live in the kit
 * on the device / a future EventMap asset), matching the Hapbeat Unity SDK.
 *
 * Liveness model: UDP is connectionless, so socket-open is NOT device presence.
 * IsConnected() == "socket is open". Device presence is tracked from PONG
 * replies (AliveDeviceCount / IsAlive). OnConnected / OnDisconnected fire only
 * on a liveness 0<->positive transition (this fixes the Unity double-fire where
 * OnConnected also fired on socket-open).
 *
 * Global address override: SetAddressOverride() forces the player/group on
 * EVERY outgoing send (Play/Stop/StopAll/StreamClip)
 * WITHOUT touching triggers or EventMap entries — the intended flow for one
 * identical build deployed to many HMDs, each pinned 1:1 to its own Hapbeat via
 * a per-launch override (optionally persisted). See ResolveTarget (Unity SDK:
 * HapbeatClient.ResolveTarget / HapbeatManager.SetAddressOverride).
 */
UCLASS()
class HAPBEATSDK_API UHapbeatSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	/** Sentinel for a disabled address-override axis (player or group). Mirrors HapbeatManager.AddressOverrideDisabled (Unity SDK). */
	static constexpr int32 AddressOverrideDisabled = -1;

	UHapbeatSubsystem();
	// Out-of-line dtor (defined in the .cpp where FHapbeatStreamWorker /
	// FHapbeatStreamRunnable are complete) so the owned stream worker can be
	// shut down and deleted with only a forward declaration in this header (the
	// generated dtor would otherwise need the full types).
	virtual ~UHapbeatSubsystem() override;

	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	/** Open the UDP broadcast socket (reusable, bound to an OS port so replies arrive here). AppName (<=16 chars) shows on the device OLED. */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Connect (Hapbeat)"))
	void Connect(int32 InPort = 7700, const FString& InAppName = TEXT(""));

	/**
	 * Play an event id present in the device kit. Target "" = broadcast.
	 *
	 * Gain is sent as given, with no upper limit: 1 plays the clip at the level
	 * the Kit stores it, above 1 louder (the same rule as a stream's gain, so a
	 * clip sounds the same played or streamed). NaN, infinity and negative
	 * values are sent as 0.
	 *
	 * Pan is -1 (left) .. 0 (center) .. +1 (right), applied by the device as a
	 * linear balance on the voice it starts (contracts DEC-055) -- so a FIRE
	 * lands off-center without any stream involved. Devices running firmware
	 * older than DEC-055 ignore it and play centered.
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Play Event (Hapbeat)"))
	void Play(const FString& EventId, float Gain = 1.0f, const FString& Target = TEXT(""), float Pan = 0.0f);

	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Stop Event (Hapbeat)"))
	void Stop(const FString& EventId, const FString& Target = TEXT(""));

	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Stop All Events (Hapbeat)"))
	void StopAll(const FString& Target = TEXT(""));

	/**
	 * Play an entry of an Event Map. Blueprint does not see this directly: a
	 * graph calls "Play Event (Hapbeat)"
	 * (UHapbeatBlueprintLibrary::PlayHapbeatEvent), which validates its Map /
	 * Entry pins and lands here; the AnimNotify lands here too.
	 *
	 * THE single runtime decision point for Command vs Stream Clip. The trigger
	 * components (UHapbeatTriggerComponent::DispatchEntry) compose their
	 * per-component multipliers and pre-seed bindings AROUND this call rather
	 * than dispatching themselves, so anything added here — the haptic delay
	 * below, for one — applies to them too. The editor's Test Play is the one
	 * remaining separate sender (FHapbeatEditorSender), by design: it runs
	 * without a game instance.
	 *
	 * Everything the entry defines (Command vs Stream Clip, the clip, gain,
	 * target, loop) comes from the asset, so the caller only says WHICH entry
	 * and WHEN. That is the whole point of the Event Map: the values stay
	 * editable by whoever is tuning the feel, without touching code.
	 *
	 * Prefer this over Play(EventId): a raw event id bypasses the Event Map, and
	 * with it the authored gain and target. UHapbeatTriggerComponent builds on
	 * the same idea and adds cooldown, per-instance gain and stream handles --
	 * use the component when an actor fires the same entry repeatedly, and this
	 * when the call site is one-off.
	 *
	 * Haptic delay: the send is held back by max(0, UHapbeatConfig::
	 * HapticDelaySeconds + entry DelayOffsetSeconds) so the haptic lands with a
	 * slow audio path (Bluetooth headphones) instead of ahead of it. A Stream
	 * Clip entry still returns its handle IMMEDIATELY — only the session start is
	 * deferred (see ComputeEffectiveDelaySeconds / FirePendingSend). At the
	 * default 0 s nothing is scheduled and this behaves exactly as before.
	 *
	 * Gain semantics for a Stream Clip entry: the authored gain
	 * (entry.Gain x manifest intensity) is the BASELINE, frozen at stream start,
	 * and GainMultiplier is the INITIAL MODULATOR — not baked into the baseline.
	 * The handle starts at baseline x multiplier, and a ParameterBinding (or
	 * SetGainMultiplier) replaces the modulator afterwards via
	 * ApplyGainModulation. Same split as Unity's HapbeatTriggerBase.FireHaptic.
	 * For a Command entry there is no modulator to keep separate, so the wire
	 * gain is simply baseline x multiplier.
	 *
	 * @param GainMultiplier Scales the entry's authored gain for this call only.
	 * @param bForceNonLoop  C++ only (deliberately not exposed on the "Play
	 *                       Hapbeat Event" node): stream a Stream Clip entry as a
	 *                       one-shot regardless of its authored loop flag. Used by
	 *                       the sequence component's start / stop shots, which must
	 *                       not leave a loop running (Unity DispatchOneShot).
	 * @param Pan            Left/right balance for THIS call, ADDED to the entry's
	 *                       authored Pan and the sum clamped to [-1, 1] (pan is
	 *                       additive where gain is multiplicative, so the
	 *                       0 + 0 = 0 default leaves behaviour unchanged). A
	 *                       Command entry carries the result on the wire (the
	 *                       device expands it per voice, DEC-055); a Stream Clip
	 *                       entry gets it written onto the returned handle BEFORE
	 *                       the session starts, where a later SetPan / binding may
	 *                       still override it.
	 * @param ExtraDelaySeconds Additional deferral for THIS call only, summed with
	 *                       the global HapticDelaySeconds and the entry's
	 *                       DelayOffsetSeconds (the total is clamped at 0). For
	 *                       gameplay timing prefer a Delay node; this exists for
	 *                       per-call latency compensation.
	 * @return The stream handle for a Stream Clip entry (for live gain / pan
	 *         modulation, or to stop just this playback); null for Command.
	 */
	UHapbeatStreamPlayback* PlayEntry(UHapbeatEventMap* Map, FGuid EntryId, float GainMultiplier = 1.0f,
		bool bForceNonLoop = false, float Pan = 0.0f, float ExtraDelaySeconds = 0.0f);

	/**
	 * Stop an entry started by PlayEntry: STOP for Command, ends the stream for
	 * Stream Clip. Deferred by the SAME haptic delay as PlayEntry, so the
	 * perceived Play->Stop interval is the one the caller asked for (parity with
	 * Unity HapbeatTriggerBase.StopHaptic).
	 *
	 * Deliberately no ExtraDelaySeconds counterpart: the per-call extra delay is a
	 * fire-side effect (Unity has no stop-side equivalent either), and applying it
	 * here would need the Stop call site to remember what the Play call site asked
	 * for to keep the interval intact.
	 */
	void StopEntry(UHapbeatEventMap* Map, FGuid EntryId);

	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Ping (Hapbeat)"))
	void Ping();

	/**
	 * Explicitly request fresh stream-lease ownership (stream-session-v2.md
	 * "Discovery lease"). Required after another writer superseded this SDK on a
	 * v2 device: periodic discovery never takes the stream back on its own.
	 * Issues a new client incarnation, forgets every v2 / unknown lease (running
	 * v2 sessions END under their old identity immediately) and PINGs; legacy
	 * endpoints keep their class and their streams. Also runs automatically when
	 * the application returns to the foreground / is reactivated. Unlike
	 * Connect() it keeps device knowledge, so legacy streams are not interrupted.
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Reacquire Stream Ownership (Hapbeat)"))
	void ReacquireStreamOwnership();

	// ---- Real-time clip streaming (Phase 3) ----

	/**
	 * Start streaming a PCM16 clip to the device as live haptics and return a
	 * handle for real-time gain / pan modulation. The SDK pre-multiplies every
	 * sample by the handle's Gain x Pan before sending, so STREAM_BEGIN carries
	 * gain = 1.0 (the device must not re-apply gain).
	 *
	 * The clip is normalized to 16 kHz stereo and mixed per endpoint: every
	 * alive device whose address matches the resolved target gets the source in
	 * its own STREAM_BEGIN/END session. Sources with different targets therefore
	 * play concurrently on their devices, and sources sharing a device are mixed.
	 * Each returned handle has independent gain, pan, loop and stop state. The
	 * mixers are paced by ONE dedicated background stream thread (created with
	 * the socket, shared by every session), so frame hitches (GC / render /
	 * physics) cannot starve the device's ring buffer, and starting or ending a
	 * session never creates or joins a thread on the game thread.
	 *
	 * @param Clip         The PCM16 clip (mono or stereo). Null / empty => warn + nullptr.
	 * @param BaselineGain Frozen author gain (entry.gain x manifest.intensity). 0..2.
	 * @param InitialGain  Initial modulator; Gain starts at Baseline x InitialGain.
	 * @param Target       Address filter ("" = broadcast).
	 * @param bLoop        Loop the clip until StopStream() / handle Stop().
	 * @param InitialPan   Pan written onto the handle BEFORE the session starts.
	 *                     It has to be set here rather than on the returned handle
	 *                     because a MONO clip is upmixed to stereo only when the
	 *                     pan is already non-zero at session start — STREAM_BEGIN
	 *                     fixes the channel count for the whole session, so a pan
	 *                     applied afterwards would have nothing to steer.
	 * @return Per-stream handle, or nullptr if the clip was invalid.
	 *
	 * Fire delivery (UHapbeatDelivery): in Fire mode a non-looping clip listed in
	 * the FIRE table is not streamed. PLAY goes out instead (the table's event id,
	 * the handle's starting gain and pan, this target), sent
	 * UHapbeatDelivery::GetCommandRepeat() times with one sequence number, and the
	 * returned handle has already finished (Stopped): writing gain, pan or rate on
	 * it changes nothing. PlayEntry's deferred start takes the same path.
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Play Stream Clip (Hapbeat)", AdvancedDisplay = "3"))
	UHapbeatStreamPlayback* StreamClip(UHapbeatClip* Clip, float BaselineGain = 1.0f, float InitialGain = 1.0f,
		const FString& Target = TEXT(""), bool bLoop = false, float InitialPan = 0.0f);

	/**
	 * Stop every source on every endpoint session: flag each session to send
	 * STREAM_END (the stream thread does so within one ~10 ms pacing pass) and
	 * mark every handle stopped. Never blocks on the stream thread; ended
	 * sessions are released by the watchdog ticker once their END is out.
	 * No-op if nothing is streaming.
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat", meta = (DisplayName = "Stop Streams (Hapbeat)"))
	void StopStream();

	/**
	 * Load every Stream Clip of Map now, keep those clips loaded for the
	 * subsystem's lifetime and pre-build their 16 kHz stereo stream PCM, so no
	 * later play of this map loads an asset or converts PCM on the game thread.
	 * PlayEntry does this automatically the first time it sees a map, and the
	 * SDK trigger components do it in BeginPlay; call it yourself (e.g. during a
	 * loading screen) for maps you only play through other paths.
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Stream", meta = (DisplayName = "Preload Event Map (Hapbeat)"))
	void PreloadEventMap(UHapbeatEventMap* Map);

	// ---- Global address override (single-app, multi-HMD 1:1 deployments) ----

	/**
	 * Force the player / group applied to EVERY outgoing command (Play/Stop/
	 * StopAll/StreamClip) at runtime. Pass
	 * AddressOverrideDisabled (-1) to leave an axis alone — a disabled axis
	 * means "don't override that axis", not "rewrite the target's value to
	 * -1"; it leaves each EventMap/trigger-authored target string exactly as
	 * authored (see UHapbeatTargetLibrary::ResolveTarget). Values outside
	 * 1..99 are normalized to AddressOverrideDisabled (NormalizeAddressOverride).
	 *
	 * When bPersist is true, the values are saved to the platform's
	 * GameUserSettings ini (section "HapbeatSDK") and restored on next launch
	 * (Initialize(), before auto-connect) — the intended flow for "one
	 * identical build deployed to many HMDs, each bound to its own Hapbeat".
	 * Mirrors HapbeatManager.SetAddressOverride (Unity SDK).
	 */
	// NOTE: the group parameter is named InGroup per this class's existing
	// `Connect(int32 InPort, const FString& InAppName)` naming convention.
	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Target", meta = (DisplayName = "Set Address Override (Hapbeat)"))
	void SetAddressOverride(int32 Player, int32 InGroup, bool bPersist = false);

	/**
	 * Clear a persisted address override (removes the GameUserSettings ini
	 * keys, if present) and revert the runtime override to disabled on both
	 * axes. There is no config-level default to fall back to — clearing
	 * simply means "stop overriding". Reuses SetAddressOverride (bPersist:
	 * false, so the just-cleared keys aren't immediately re-saved). Mirrors
	 * HapbeatManager.ClearPersistedAddressOverride (Unity SDK).
	 */
	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Target", meta = (DisplayName = "Clear Saved Address Override (Hapbeat)"))
	void ClearPersistedAddressOverride();

	/**
	 * Read the SAVED address override without applying it — what the next launch
	 * on this machine would start with, which is not necessarily what is running
	 * now (SetAddressOverride with bPersist false changes one and not the other).
	 * Both out params come back as AddressOverrideDisabled (-1) when their key is
	 * absent. Returns true if either key is present.
	 *
	 * Static, and free of any subsystem state, so tooling and UI can ask before a
	 * session exists. Mirrors HapbeatManager.TryGetPersistedAddressOverride
	 * (Unity SDK); like NormalizeAddressOverride it is a plain public static
	 * rather than a UFUNCTION, matching the Unity method it mirrors.
	 */
	static bool TryGetPersistedAddressOverride(int32& OutPlayer, int32& OutGroup);

	/**
	 * Save the per-machine address override without requiring a running game
	 * instance. Editor tooling uses this to prepare the next PIE or packaged
	 * launch. Build-pinned axes are deliberately left out of the saved value:
	 * their value always comes from UHapbeatConfig instead.
	 *
	 * When a game is already running, call SetAddressOverride(..., true)
	 * instead so the new value takes effect immediately as well as persisting.
	 */
	static void SavePersistedAddressOverride(int32 Player, int32 InGroup);

	/** Remove the per-machine override written by SavePersistedAddressOverride.
	 * This does not change an already-running subsystem; use
	 * ClearPersistedAddressOverride() for that case. */
	static void RemovePersistedAddressOverride();

	/** Currently effective forced player number, or AddressOverrideDisabled (-1) if this axis doesn't override the target's player. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Target", meta = (DisplayName = "Get Override Player (Hapbeat)"))
	int32 GetOverridePlayer() const { return OverridePlayer; }

	/** Currently effective forced group number, or AddressOverrideDisabled (-1) if this axis doesn't override the target's group. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Target", meta = (DisplayName = "Get Override Group (Hapbeat)"))
	int32 GetOverrideGroup() const { return OverrideGroup; }

	/**
	 * Clamp an override value to the valid device-addressing range (1..99).
	 * Anything outside that range (including the disabled sentinel -1) is
	 * normalized to AddressOverrideDisabled. Mirrors
	 * HapbeatClient.NormalizeOverride (Unity SDK); exposed as a public static
	 * (not BlueprintCallable — matches the Unity method it mirrors) so any
	 * future tooling reading the persisted ini values can reuse the same clamp.
	 */
	static int32 NormalizeAddressOverride(int32 Value) { return (Value >= 1 && Value <= 99) ? Value : AddressOverrideDisabled; }

	/**
	 * Socket is open and ready to send. UDP is connectionless: this stays true
	 * even with no device powered on. For device presence use IsAlive() /
	 * GetAliveDeviceCount().
	 */
	UFUNCTION(BlueprintPure, Category = "Hapbeat", meta = (DisplayName = "Is Connected (Hapbeat)"))
	bool IsConnected() const { return Socket != nullptr; }

	/** Number of distinct devices that returned a PONG within max(5s, PingInterval*3). */
	UFUNCTION(BlueprintPure, Category = "Hapbeat", meta = (DisplayName = "Get Alive Device Count (Hapbeat)"))
	int32 GetAliveDeviceCount() const;

	/** True if at least one device is responsive. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat", meta = (DisplayName = "Is Device Alive (Hapbeat)"))
	bool IsAlive() const { return GetAliveDeviceCount() > 0; }

	/** True while at least one endpoint-scoped clip stream session is active. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat", meta = (DisplayName = "Is Streaming (Hapbeat)"))
	bool IsStreaming() const { return StreamSessions.Num() > 0; }

	/** First active local source, or nullptr. Hold StreamClip's return value for source-specific control. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat", meta = (DisplayName = "Get Active Stream Playback (Hapbeat)"))
	UHapbeatStreamPlayback* GetActivePlayback() const;

	/** Fires when a device first becomes reachable (alive count 0 -> positive). */
	UPROPERTY(BlueprintAssignable, Category = "Hapbeat", meta = (DisplayName = "On Connected (Hapbeat)"))
	FHapbeatOnConnected OnConnected;

	/** Fires when the last reachable device ages out (alive count positive -> 0). */
	UPROPERTY(BlueprintAssignable, Category = "Hapbeat", meta = (DisplayName = "On Disconnected (Hapbeat)"))
	FHapbeatOnDisconnected OnDisconnected;

	/** Fires when a device returns an ERROR packet. */
	UPROPERTY(BlueprintAssignable, Category = "Hapbeat", meta = (DisplayName = "On Error (Hapbeat)"))
	FHapbeatOnError OnError;

	/** Fires for every PONG (one per responsive device per ping on broadcast). */
	UPROPERTY(BlueprintAssignable, Category = "Hapbeat", meta = (DisplayName = "On Pong (Hapbeat)"))
	FHapbeatOnPong OnPong;

private:
	friend class FHapbeatStreamSubsystemRoutingTest;
	friend class FHapbeatStreamLegacyFallbackSubsystemTest;
	friend class FHapbeatStreamReacquireOwnershipTest;
	friend class FHapbeatStreamIdentityUpdateDiscoveryTest;
	friend class FHapbeatStreamWorkerSessionTest;
	friend class FHapbeatClipPreloadCacheTest;
	friend class FHapbeatFireDeliveryTest;
	void SendPacket(const TArray<uint8>& Packet);

	// ---- Haptic delay (PlayEntry / StopEntry only) ----

	/**
	 * Effective deferral for this entry: max(0, global HapticDelaySeconds +
	 * entry DelayOffsetSeconds + the call site's ExtraDelaySeconds). Port of Unity
	 * HapbeatTriggerBase.ComputeEffectiveDelaySeconds — a negative per-entry
	 * offset pulls the haptic earlier but can never go below "now".
	 *
	 * The wait itself is a GameInstance timer, so it runs on WORLD time: time
	 * dilation stretches it and a paused game holds it. Unity waits in unscaled
	 * real time (WaitForSecondsRealtime) instead. At the sub-100 ms values this
	 * setting is for, the difference only shows in slow-motion / paused play.
	 *
	 * The global value is read LIVE from GetDefault<UHapbeatConfig>() rather than
	 * seeded into a member in Initialize() like Port / PingInterval: Unity reads
	 * it live too, so editing the delay in Project Settings retunes the feel
	 * without restarting PIE. Already-pending sends are NOT re-timed by such an
	 * edit — Unity's flush machinery for that (HapbeatManager.OnHapticDelayChanged
	 * / FlushPendingDelayCoroutines) is deliberately not ported for v1; the next
	 * fire picks the new value up.
	 */
	float ComputeEffectiveDelaySeconds(const FHapbeatEventEntry& Entry, float ExtraDelaySeconds = 0.0f) const;

	/**
	 * Register Pending on the GameInstance timer manager and keep it (with its
	 * timer handle) in PendingSends until it fires or is cancelled. Returns false
	 * if no timer manager was available, in which case nothing was scheduled.
	 */
	bool SchedulePendingSend(FHapbeatPendingSend&& Pending, float DelaySeconds);

	/** Timer callback: pull the record out of PendingSends and perform the send it was holding. */
	void FirePendingSend(uint32 PendingId);

	/** Clear every outstanding delay timer (teardown). Nothing pending is flushed early — a haptic nobody is around to feel is just noise on the wire. */
	void CancelPendingSends();

	/**
	 * Everything StreamClip does once the handle exists: join a compatible active
	 * session or create a new one, ensure the socket, resolve the target, snapshot
	 * the unicast destinations and hand the session to the stream worker. Split out so the
	 * delayed path can create the handle NOW and start the session LATER on the
	 * very same handle. Returns false if the session could not be started
	 * (the playback is not retained in ActivePlaybacks in that case).
	 */
	bool StartStreamSession(UHapbeatClip* Clip, UHapbeatStreamPlayback* Playback, const FString& Target, bool bLoop);
	/**
	 * Fire delivery (UHapbeatDelivery::ShouldFire): when it applies, send PLAY with
	 * the handle's current gain and pan to Target instead of streaming, mark the
	 * handle Stopped and return true. False (nothing sent) when the clip streams.
	 * The first substitution is logged once.
	 */
	bool TryFireInsteadOfStream(UHapbeatClip* Clip, UHapbeatStreamPlayback* Playback, const FString& Target, bool bLoop);
	/**
	 * PLAY sent Repeat times with ONE sequence number: the first now, the rest
	 * IntervalMs apart from a core ticker (never blocking the game thread). The
	 * device drops a repeated (sender, seq) within 500 ms, so a lost datagram is
	 * covered without a second voice.
	 */
	void PlayRepeated(const FString& EventId, float Gain, const FString& Target, float Pan, int32 Repeat, float IntervalMs);
	/** Play gain on the wire: as given, with no upper limit; NaN, infinity and negative values are 0. */
	static float SanitizePlayGain(float Gain);
	/**
	 * Record a PONG-confirmed exact endpoint (migrating one unambiguous expired
	 * route/address, together with its END time and stream class/lease state).
	 * Returns the endpoint key the PONG now lives under.
	 */
	FString RegisterStreamEndpoint(const FString& Ip, int32 InPort, const FString& Address, double NowSeconds);
	/** Recompute each active source's effective target from its authored target and the live override. */
	void RefreshStreamSourceTargets();
	/** Request immediate discovery only while an active source has no matching exact endpoint. */
	void RequestStreamDiscoveryForDeferredSources();
	void ReconcileStreamSources();
	void StopStreamSession(const FString& EndpointKey);
	void AbandonStreamSession(const FString& EndpointKey);
	void StartEndpointSession(const FString& EndpointKey);
	bool NormalizeClipToCanonical(const UHapbeatClip* Clip, TArray<uint8>& OutPcm16) const;
	/**
	 * Clip's canonical (16 kHz stereo PCM16) bytes from CanonicalPcmCache, built
	 * by NormalizeClipToCanonical on the first request only. nullptr if the clip
	 * cannot be normalized. The pointer is valid until the cache is next modified.
	 */
	const TArray<uint8>* FindOrBuildCanonicalPcm(const UHapbeatClip* Clip);
#if WITH_EDITOR
	/** Drop a clip's cached canonical PCM when the editor modifies / re-imports / undoes it. */
	void HandleClipObjectModified(UObject* Object);
	void HandleClipPropertyChanged(UObject* Object, struct FPropertyChangedEvent& Event);
#endif

	/**
	 * Create the persistent stream worker thread if it is not running. Called by
	 * Connect() once the socket exists (never from a gameplay event). Returns
	 * false if the thread could not be created.
	 */
	bool EnsureStreamWorker();
	/**
	 * Teardown only (Deinitialize / dtor): flag every session to END, let the
	 * worker send those ENDs in one final pass, join it once and release every
	 * session. After this returns the socket may be destroyed.
	 */
	void ShutdownStreamWorker();
	/** Stop every session (to the retiring list) and every source; no ticker handling, no join. */
	void RetireAllStreamSessions();
	/**
	 * Release retiring sessions whose worker has finished them. A finished
	 * LEGACY session records its END time here (the 300 ms legacy guard starts
	 * when its END has actually been sent).
	 */
	void ReapRetiredStreamSessions();
	/** A legacy session for this endpoint (or route) is still retiring, i.e. its END may not be out yet. */
	bool IsLegacyStreamRetiring(const FString& EndpointKey, const FString& RouteKey) const;

	/**
	 * Send a PLAY / STOP / STOP_ALL packet. Routing (verbatim parity with Unity
	 * HapbeatClient.SendCommandRaw, commit 97c2988):
	 *   (a) command-unicast disabled            -> broadcast
	 *   (b) each device whose last PONG is within the liveness window AND whose
	 *       reported address matches ResolvedTarget -> unicast
	 *   (c) a known device with NO reported address -> unicast anyway (fail-open:
	 *       older firmware, or its first PONG carried no address extension)
	 *   (d) nothing was sent (no live device, or every address mismatched)
	 *       -> BROADCAST fallback
	 * Never both (no double delivery: the same PLAY would fire twice).
	 *
	 * (d) is deliberately a fallback and NOT "skip": the firmware re-applies
	 * addressMatch() to every PLAY/STOP/STOP_ALL it receives, so a broadcast can
	 * never actuate a device the target didn't address — skipping would only save
	 * airtime, at the price of silently losing a command whenever our cached
	 * address is stale (the device's group/player was just changed and its next
	 * PONG hasn't landed). For STOP/STOP_ALL that silent loss means a looping
	 * event never stops.
	 */
	void SendCommandPacket(const TArray<uint8>& Packet, const FString& ResolvedTarget);


	/**
	 * AppName as it goes on the wire: the stored (raw, templated) name with the
	 * "<p>" / "<g>" address-override placeholders substituted for the CURRENT
	 * override, so a templated name tracks SetAddressOverride live on the device
	 * OLED. BuildConnectStatus applies the 16-char cap afterwards. Parity with
	 * HapbeatManager.AppName (Unity SDK).
	 */
	FString AppNameForWire() const;

	/**
	 * Thread-safe: guarded by SeqLock so both the game thread (Play/Stop/
	 * StopAll/Ping/CONNECT_STATUS) and the dedicated stream
	 * thread's STREAM_BEGIN/DATA/END draw from the SAME monotonic counter,
	 * matching Unity's single locked _sequenceNumber (HapbeatClient.cs
	 * _seqLock) shared across its main + background mixer threads.
	 */
	uint16 NextSeq();

	/** Send PING + CONNECT_STATUS, then diff the alive set and raise events. Bound to the FTSTicker. */
	bool TickKeepAlive(float DeltaSeconds);

	/**
	 * Game-thread watchdog: drains per-source EOFs, releases endpoint sessions
	 * the worker has finished (natural completion) and retiring sessions whose
	 * END is out, and reconciles sources. Never joins a thread. Bound to a
	 * dedicated FTSTicker registered only while streaming. Returns false
	 * (auto-unregisters the ticker) once no source, session or retiring session
	 * is left; true to keep polling.
	 */
	bool TickStream(float DeltaSeconds);

	/** FUdpSocketReceiver callback — runs on the receiver worker thread. */
	void HandleReceivedData(const FArrayReaderPtr& Reader, const FIPv4Endpoint& Sender);
	/**
	 * Resolve PONG RTT on the game thread. An unsolicited PONG with timestamp 0
	 * has no clock sample, so it intentionally reports 0 rather than treating
	 * the Unix epoch as a multi-decade round trip. The pending entry is NOT
	 * consumed: a broadcast PING is answered by every device, and each reply has
	 * to be able to correlate its stream class / lease (stream-session-v2.md).
	 * Entries age out in Ping().
	 */
	static int64 ResolvePongRttUs(const TMap<uint16, FHapbeatPendingPing>& InPendingPings,
		uint16 PongSeq, int64 NowMonotonicUs, int64 EchoedTimestampUs, int64 NowUnixUs);

	/**
	 * Game-thread half of PONG handling (marshalled from HandleReceivedData):
	 * stream class / lease classification (HapbeatStreamSessionContract::
	 * EvaluatePongLease), liveness, endpoint registration and reconciliation.
	 */
	void HandlePongGameThread(const FString& SenderIp, int32 SenderPort, uint16 PongSeq, int64 NowMonotonicUs,
		const FHapbeatProtocol::FPongInfo& Pong);

	/** Fresh nonzero random client incarnation (stream-session-v2.md "Discovery lease"). */
	static uint64 CreateClientIncarnation();

	/** Apply a parsed PONG/ERROR result on the game thread (marshalled from the worker thread). */
	void OnPongGameThread(const FString& Endpoint, int64 RttUs, const FString& DeviceName, const FString& Address, const FString& Firmware);
	void OnErrorGameThread(const FString& Message);

	/** Re-evaluate the alive set and fire OnConnected/OnDisconnected on a 0<->positive change. Game thread only. */
	void EvaluateLivenessTransition();

	/** Local monotonic microseconds (for PING send time / RTT). */
	int64 NowMicros() const;
	/** Unix-epoch microseconds (the PING timestamp field on the wire). */
	int64 UnixMicros() const;

	/**
	 * Ticker period while NO device has answered yet. The keep-alive ticker runs
	 * at this rate and only actually sends every KeepAliveIntervalSeconds(), so a
	 * cold start discovers a device in well under a second instead of waiting a
	 * full PingInterval (devices reply to PING, never to CONNECT_STATUS).
	 * Also makes liveness/aging re-evaluate at this cadence.
	 */
	static constexpr float DiscoveryTickSeconds = 0.25f;

	/**
	 * Upper bound on the extended-PING cadence while any endpoint is v2. A v2
	 * receiver expires a non-active lease slot 15 s after the last PING
	 * (stream-session-v2.md "Discovery lease"); a longer PingInterval would let
	 * the next BEGIN go out under a ticket the device has already dropped.
	 */
	static constexpr float V2LeaseRefreshSeconds = 5.0f;

	/**
	 * How often to actually send PING + CONNECT_STATUS: fast until a device
	 * answers, then PingInterval (capped at V2LeaseRefreshSeconds while a v2
	 * endpoint is known).
	 */
	float KeepAliveIntervalSeconds() const
	{
		return ComputeKeepAliveIntervalSeconds(GetAliveDeviceCount(), HasV2StreamEndpoint(), PingInterval);
	}
	static float ComputeKeepAliveIntervalSeconds(int32 AliveDeviceCount, bool bHasV2Endpoint, float InPingInterval)
	{
		if (AliveDeviceCount <= 0)
		{
			return DiscoveryTickSeconds;
		}
		return bHasV2Endpoint ? FMath::Min(InPingInterval, V2LeaseRefreshSeconds) : InPingInterval;
	}

	/** Any known endpoint classified v2 (usable or not). */
	bool HasV2StreamEndpoint() const;

	/**
	 * Send one discovery PING if a socket is open (never opens one). The
	 * automation seam records the request instead of sending.
	 */
	void RequestDiscoveryPing();

	/** Foreground / reactivation hook: ReacquireStreamOwnership, debounced, on the game thread. */
	void HandleApplicationForeground();
	void BindApplicationLifecycle();
	void UnbindApplicationLifecycle();
	FDelegateHandle EnteredForegroundHandle;
	FDelegateHandle ReactivatedHandle;
	FDelegateHandle SlateActivationHandle;
	/** FPlatformTime::Seconds() of the last ReacquireStreamOwnership (debounces duplicate lifecycle events). */
	double LastReacquireSeconds = -1.0e9;
	/** Rate limit for the PING sent when an identity update leaves a known device's new key unclassified. */
	double LastIdentityDiscoveryPingSeconds = -1.0e9;

	/** FPlatformTime::Seconds() of the last keep-alive send (gates the tick above). */
	double LastKeepAliveSendTime = 0.0;

	/** Seconds within which a PONG counts a device as alive. */
	double AliveTimeoutSeconds() const { return FMath::Max(5.0, static_cast<double>(PingInterval) * 3.0); }

	/**
	 * Send on every candidate broadcast destination.
	 *
	 * Reserved for PING and CONNECT_STATUS: both are idempotent, so a device
	 * reachable on two of them just receives the message twice with no visible
	 * effect -- whereas duplicating PLAY would fire the haptic twice on firmware
	 * that predates sequence de-duplication. This fan-out is what reaches a
	 * device the limited broadcast never gets to on a multi-homed host, and the
	 * PONG it provokes is what pins playback to the right subnet.
	 */
	void SendDiscoveryPacket(const TArray<uint8>& Packet);

	/** Pin broadcasts to the subnet a device actually replied from. First reply wins. */
	void LockRouteFor(const FString& DeviceIp);

	/** The single address a broadcast currently goes to. */
	const TSharedPtr<FInternetAddr>& CurrentBroadcastAddr() const;

	FSocket* Socket = nullptr;
	FUdpSocketReceiver* Receiver = nullptr;
	TSharedPtr<FInternetAddr> BroadcastAddr;
	/**
	 * Candidate broadcast destinations, rebuilt on every Connect(): a host's
	 * interfaces change when a laptop is docked, a VPN comes up or Wi-Fi moves
	 * to another network. See HapbeatNetInterfaces.h for why this is not just
	 * 255.255.255.255.
	 */
	TArray<FHapbeatBroadcastRoute> BroadcastRoutes;
	/** Index into BroadcastRoutes once a device has answered; INDEX_NONE until then. */
	int32 LockedRouteIndex = INDEX_NONE;
	/**
	 * Whether the current send outage has already been reported. A link that
	 * fails keeps failing, and a clip stream sends roughly 100 packets a second,
	 * so an unguarded warning would bury the log an operator needs. Cleared by
	 * the next successful send, so a later, unrelated outage is still reported.
	 */
	bool bLoggedSendError = false;
	int32 Port = 7700;
	/**
	 * Group byte for CONNECT_STATUS (device OLED display only, never routing):
	 * the active override group when set, or 0 otherwise. Verbatim port of
	 * HapbeatManager.ConnectStatusGroupByte (Unity SDK) — the config-level
	 * UHapbeatConfig::Group is deliberately NOT sent here (parity with Unity,
	 * where the OLED group display tracks the address override exclusively).
	 */
	uint8 ConnectStatusGroupByte() const { return OverrideGroup >= 1 ? static_cast<uint8>(OverrideGroup) : 0; }
	FString AppName;
	uint16 Seq = 0;
	/** Guards Seq — shared by the game thread and the stream thread since 2026-07-25 (see NextSeq()). */
	FCriticalSection SeqLock;
	float PingInterval = 5.0f; // seeded from UHapbeatConfig::PingInterval in Initialize

	FTSTicker::FDelegateHandle KeepAliveHandle;

	// --- liveness / RTT state (game-thread mutated, but the receiver thread also
	//     touches DevicePongTimes via a marshalled game-thread task, never directly) ---

	/** Last PONG time (FPlatformTime::Seconds) keyed by sender IP string. */
	TMap<FString, double> DevicePongTimes;
	/** seq -> outstanding PING (send time for RTT, wire timestamp + incarnation for lease correlation). */
	TMap<uint16, FHapbeatPendingPing> PendingPings;
	/**
	 * Client incarnation written into every extended PING. Regenerated (nonzero)
	 * in Connect() and ReacquireStreamOwnership() (explicit, or on foreground
	 * resume); periodic discovery keeps it unchanged. Game thread only.
	 */
	uint64 ClientIncarnation = 0;
	/** Last PING wire timestamp; PING timestamps are made strictly increasing so reply order is total. */
	int64 LastPingTimestampUs = 0;
	/** Previous alive count, for edge detection. -1 = "never evaluated". */
	int32 PrevAliveCount = -1;
	/** Set once Deinitialize starts so SendPacket cannot lazily re-open the socket during teardown. */
	bool bShuttingDown = false;

	// --- haptic delay: sends waiting on a timer (see SchedulePendingSend) ---

	/**
	 * Outstanding deferred sends, keyed by an id that only ever grows. A map
	 * (rather than an array) so a record can be removed by the very callback it
	 * fires — fired and cancelled entries both leave, nothing accumulates over a
	 * session. Empty whenever the delay is 0, which is the default.
	 */
	UPROPERTY()
	TMap<uint32, FHapbeatPendingSend> PendingSends;

	/** Source of the PendingSends keys. Never reused, so a stale timer callback cannot hit a newer record. */
	uint32 NextPendingSendId = 0;

	// --- global address override (see SetAddressOverride / ResolveTarget) ---

	/** Effective (already-normalized) forced player. AddressOverrideDisabled (-1) = disabled.
	 * Populated from GConfig (if persisted) in Initialize(), before auto-connect. */
	int32 OverridePlayer = AddressOverrideDisabled;
	/** Effective (already-normalized) forced group. AddressOverrideDisabled (-1) = disabled. */
	int32 OverrideGroup = AddressOverrideDisabled;

	// --- streaming; game-thread-owned handles, but the actual pacing/sending
	//     runs on ONE persistent stream worker thread (FHapbeatStreamWorker),
	//     created with the socket and joined only at teardown (see the
	//     FHapbeatStreamWorker / FHapbeatStreamRunnable class docs for the full
	//     threading contract) ---

	/** The persistent stream worker; created in Connect(), shut down in Deinitialize()/dtor. */
	FHapbeatStreamWorker* StreamWorker = nullptr;

	/**
	 * Clips loaded by PreloadEventMap. UPROPERTY keeps them from being garbage
	 * collected (FHapbeatEventEntry::StreamClip is a soft pointer), so a later
	 * play never loads the asset again.
	 */
	UPROPERTY()
	TSet<TObjectPtr<UHapbeatClip>> PinnedStreamClips;
	/** Maps PreloadEventMap has already run for (PlayEntry preloads on first use). */
	TSet<TObjectKey<UHapbeatEventMap>> PreloadedEventMaps;
	/** NormalizeClipToCanonical output per clip; built once, dropped in editor when the clip changes. */
	TMap<TObjectKey<UHapbeatClip>, TArray<uint8>> CanonicalPcmCache;
#if WITH_EDITOR
	FDelegateHandle ClipObjectModifiedHandle;
	FDelegateHandle ClipPropertyChangedHandle;
#endif

	/**
	 * Active local source handles. UPROPERTY roots every source while the shared
	 * wire session is alive; finished one-shots are pruned by TickStream while a
	 * looping sibling continues. The worker only touches their atomic mirrors.
	 */
	UPROPERTY()
	TArray<TObjectPtr<UHapbeatStreamPlayback>> ActivePlaybacks;

	struct FStreamSource
	{
		TArray<uint8> CanonicalPcm16;
		/** Immutable target supplied by StreamClip/EventMap; overrides never mutate this authored value. */
		FString AuthoredTarget;
		/** Effective target used to assign this logical source to PONG-confirmed endpoint sessions. */
		FString ResolvedTarget;
		TWeakObjectPtr<UHapbeatStreamPlayback> Playback;
		TSet<FString> EndpointKeys;
		TSet<FString> CompletedEndpointKeys;
	};

	struct FStreamEndpoint
	{
		FString Ip;
		int32 Port = 0;
		FString Address;
		double LastPongSeconds = 0.0;
		/** Unknown until a matched reply to this SDK's extended PING classifies it (v2 or legacy). */
		FHapbeatStreamEndpointLeaseState LeaseState;
	};

	struct FStreamSession
	{
		/** Shared with the stream worker, which drops its reference once Step() finishes the session. */
		TSharedPtr<FHapbeatStreamRunnable, ESPMode::ThreadSafe> Runnable;
		TSet<FGuid> SourceIds;
		/** Immutable for the session: the END goes out in this format even after a class change. */
		EHapbeatStreamWireFormat Format = EHapbeatStreamWireFormat::LegacyV1;
		/** SessionV2 only. */
		FHapbeatStreamSessionIdentity Identity;
	};

	/**
	 * The endpoint state a PONG from (Ip, Port, Address) will be registered into:
	 * the exact endpoint, or the one unambiguous migration candidate that
	 * RegisterStreamEndpoint would move. nullptr for a brand-new endpoint.
	 */
	const FStreamEndpoint* FindEndpointForRegistration(
		const FString& Ip, int32 InPort, const FString& Address, double NowSeconds) const;

	/** Sources may be assigned to this endpoint: Legacy, or a usable v2 lease for the current incarnation. */
	bool IsEndpointStreamable(const FStreamEndpoint& Endpoint) const;

	/** The running session still matches its endpoint's class (and, for v2, its lease). */
	bool IsSessionCurrentForEndpoint(const FStreamSession& Session, const FStreamEndpoint& Endpoint) const;

	/**
	 * Next generation per lease (Unity HapbeatEndpointStreamMixer._nextGenerationByLease).
	 * Never reset while the subsystem lives, so a generation is never reused under a lease.
	 */
	TMap<FHapbeatStreamLeaseIdentity, uint32> NextGenerationByLease;

	/** PONG-confirmed exact endpoints; STREAM packets are never broadcast. */
	TMap<FString, FStreamEndpoint> StreamEndpoints;
	/** Logical sources, each independently assigned to matching endpoint sessions. */
	TMap<FGuid, FStreamSource> StreamSources;
	/** One runnable per exact PONG endpoint, all driven by StreamWorker. */
	TMap<FString, FStreamSession> StreamSessions;

	/** A session stopped/abandoned on the game thread whose END the worker may not have sent yet. */
	struct FRetiringStreamSession
	{
		TSharedPtr<FHapbeatStreamRunnable, ESPMode::ThreadSafe> Runnable;
		FString EndpointKey;
		/** Ip|Address of the endpoint when it retired (legacy route guard). */
		FString RouteKey;
		EHapbeatStreamWireFormat Format = EHapbeatStreamWireFormat::LegacyV1;
		/** Abandoned routes send no END, so they arm no legacy guard. */
		bool bAbandoned = false;
	};
	/**
	 * Sessions retired by StopStreamSession / AbandonStreamSession, released by
	 * ReapRetiredStreamSessions once IsFinished(). The game thread never joins.
	 */
	TArray<FRetiringStreamSession> RetiringStreamSessions;
	/**
	 * Last LEGACY END time per endpoint / route+address; enforces the 300 ms
	 * END->BEGIN guard for pre-v2 receivers only. Recorded when the finished
	 * session is observed (its END is out); while a legacy session is still
	 * retiring its endpoint does not start either. v2 sessions never record here
	 * and never wait (stream-session-v2.md "Legacy receiver fallback (SDK)").
	 */
	TMap<FString, double> StreamSessionEndedAt;
	TMap<FString, double> StreamRouteEndedAt;

	/** Game-thread watchdog ticker driving TickStream; valid while sources are active or Deferred, or sessions are retiring. */
	FTSTicker::FDelegateHandle StreamTickHandle;

	/** Send-ahead lead for streaming; seeded from UHapbeatConfig in Initialize. */
	float StreamSendAheadSeconds = 0.05f;

	/** Config: unicast PLAY/STOP/STOP_ALL to known devices instead of broadcasting (UHapbeatConfig::bCommandUnicast). */
	bool bCommandUnicast = true;

	/**
	 * Last address each device reported in its PONG extension (device-addressing
	 * §5.4), keyed by sender IP. A device with no entry is "unknown" and is kept
	 * (fail-open) by both unicast filters — firmware predating the extension, or
	 * a PONG that hasn't landed yet, must not silently lose its haptics.
	 * Game-thread only (written from the marshalled PONG handler). Cleared on
	 * Connect(): device knowledge is per-connection, since after a Wi-Fi change
	 * the same IPs may belong to different devices.
	 */
	TMap<FString, FString> DeviceAddresses;

#if WITH_DEV_AUTOMATION_TESTS
	/** Test-only discovery seam: records a request without opening or sending on a UDP socket. */
	bool bSuppressStreamDiscoveryForAutomationTest = false;
	int32 StreamDiscoveryRequestCount = 0;
	/**
	 * Test-only session seam: when bound, StartEndpointSession builds its runnable
	 * here (a recording runner whose SendRaw never touches a socket; the subsystem
	 * takes ownership) and no socket is required — the stream worker is then
	 * started on demand. Arguments: first source id, its PCM, BEGIN target,
	 * mirror, wire format and session identity.
	 */
	TFunction<FHapbeatStreamRunnable*(const FGuid&, TArray<uint8>&&, const FString&,
		TSharedRef<FHapbeatStreamGainMirror, ESPMode::ThreadSafe>, EHapbeatStreamWireFormat,
		const FHapbeatStreamSessionIdentity&)> StreamRunnableFactoryForAutomationTest;
	/** Test-only: how many times FindOrBuildCanonicalPcm actually normalized a clip. */
	int32 CanonicalPcmBuildCountForAutomationTest = 0;
	/** Test-only command seam: when bound, SendCommandPacket hands each PLAY / STOP / STOP_ALL here and sends nothing. */
	TFunction<void(const TArray<uint8>&, const FString&)> CommandPacketSinkForAutomationTest;
#endif
	/** The first Fire substitution has been logged (once per subsystem). */
	bool bLoggedFireSubstitution = false;
};
