// Copyright (c) 2026 Hapbeat. MIT License.
#include "HapbeatStreamPlayback.h"

#include "GameFramework/Actor.h" // AActor: the playback's origin (SetOwnerActor)
#include "HapbeatDelivery.h"      // ToSendGain: the gain rule PLAY uses too

void UHapbeatStreamPlayback::Init(float Baseline, float InitialModulator)
{
	Id = FGuid::NewGuid();
	BaselineGain = Baseline;
	Gain = UHapbeatDelivery::ToSendGain(Baseline * InitialModulator);
	Pan = 0.0f;
	PlaybackRate = 1.0f;
	bLoop = false;
	bStopped = false;
	Status = EHapbeatStreamPlaybackStatus::Deferred;
	DeferredReason = EHapbeatStreamDeferredReason::NoResolvedEndpoint;

	// GetMirror() lazily creates on first call — always fine here since Init()
	// is only ever called from the game thread (StreamClip), same as every
	// other mutator below.
	TSharedRef<FHapbeatStreamGainMirror, ESPMode::ThreadSafe> M = GetMirror();
	M->Gain.store(Gain, std::memory_order_relaxed);
	M->Pan.store(Pan, std::memory_order_relaxed);
	M->PlaybackRate.store(PlaybackRate, std::memory_order_relaxed);
	M->bLoop.store(bLoop, std::memory_order_relaxed);
	M->bStopped.store(false, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::ApplyGainModulation(float Modulator)
{
	// Single source of truth for the gain formula (imperative + declarative
	// callers both route here). No upper limit, the same rule as PLAY, so a
	// clip is as strong streamed as played from the Kit (ToSendGain).
	Gain = UHapbeatDelivery::ToSendGain(BaselineGain * Modulator);
	GetMirror()->Gain.store(Gain, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::SetPan(float NewPan)
{
	Pan = FMath::Clamp(NewPan, -1.0f, 1.0f);
	GetMirror()->Pan.store(Pan, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::SetPlaybackRate(float NewRate)
{
	PlaybackRate = FMath::Clamp(NewRate, 0.25f, 4.0f);
	GetMirror()->PlaybackRate.store(PlaybackRate, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::SetLoop(bool bNewLoop)
{
	bLoop = bNewLoop;
	GetMirror()->bLoop.store(bLoop, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::Stop()
{
	bStopped = true;
	Status = EHapbeatStreamPlaybackStatus::Stopped;
	DeferredReason = EHapbeatStreamDeferredReason::None;
	GetMirror()->bStopped.store(true, std::memory_order_relaxed);
}

void UHapbeatStreamPlayback::SetDeferredNoEndpoint()
{
	if (!IsStopped())
	{
		Status = EHapbeatStreamPlaybackStatus::Deferred;
		DeferredReason = EHapbeatStreamDeferredReason::NoResolvedEndpoint;
	}
}

void UHapbeatStreamPlayback::SetActive()
{
	if (!IsStopped())
	{
		Status = EHapbeatStreamPlaybackStatus::Active;
		DeferredReason = EHapbeatStreamDeferredReason::None;
	}
}

bool UHapbeatStreamPlayback::IsStopped() const
{
	// The worker marks an individual one-shot complete through the atomic mirror;
	// read it here so Blueprint/game-thread polling does not incorrectly report
	// that source active while sibling sources keep the shared session alive.
	return bStopped || (Mirror.IsValid()
		&& Mirror->bStopped.load(std::memory_order_relaxed));
}

void UHapbeatStreamPlayback::SetOwnerActor(AActor* InOwner)
{
	// Not mirrored: the origin is only ever read on the game thread (by the
	// parameter bindings), never by the stream thread.
	OwnerActor = InOwner;
}

AActor* UHapbeatStreamPlayback::GetOwnerActor() const
{
	return OwnerActor.Get();
}

void UHapbeatStreamPlayback::GetStereoChannelGains(float& OutL, float& OutR) const
{
	// Linear balance, NOT equal-power (see header). Center = passthrough.
	// (The stream thread computes this SAME formula independently from the
	// atomic Pan mirror — see FHapbeatStreamer::Tick — rather than calling
	// this const method, to avoid ever touching this UObject off the game
	// thread. Keep both formulas identical if this one ever changes.)
	OutL = Pan <= 0.0f ? 1.0f : 1.0f - Pan;
	OutR = Pan >= 0.0f ? 1.0f : 1.0f + Pan;
}

TSharedRef<FHapbeatStreamGainMirror, ESPMode::ThreadSafe> UHapbeatStreamPlayback::GetMirror()
{
	if (!Mirror.IsValid())
	{
		Mirror = MakeShared<FHapbeatStreamGainMirror, ESPMode::ThreadSafe>();
	}
	return Mirror.ToSharedRef();
}
