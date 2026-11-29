// Copyright (c) 2026 Hapbeat. MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "HapbeatDelivery.generated.h"

class UHapbeatClip;

/** How a non-looping StreamClip whose clip is in the FIRE table reaches the device. */
UENUM(BlueprintType)
enum class EHapbeatDeliveryMode : uint8
{
	/** Every clip streams from the host (the default). */
	Stream,
	/**
	 * A non-looping clip listed in the FIRE table is played from the device's Kit by a PLAY command;
	 * every other clip (loops, clips not in the table) still streams.
	 */
	Fire
};

/**
 * Delivery mode and FIRE table (the Unreal sibling of Unity's Hapbeat.HapbeatDelivery / HapbeatFireTable).
 *
 * In Fire mode UHapbeatSubsystem::StreamClip (and every path that reaches it: PlayEntry / Play Hapbeat
 * Event, deferred or not) sends PLAY (event id from the table, the stream's gain and pan, the same target)
 * instead of streaming, when the clip does not loop and the FIRE table lists it. The handle it returns has
 * already finished: later gain / pan / rate writes change nothing. So only clips that never loop and whose
 * gain / pan / rate the game does not move while they play belong in the table.
 *
 * The FIRE table is Content/Hapbeat/FireTable/HapbeatFireTable.json of the project, read on first use:
 *   {"version": 1, "kit": "<kit>", "clips": {"<UHapbeatClip asset name>": "<kit>.<event>"}}
 * The SDK stages that file with the build (UFS) when it exists. Without it every clip streams.
 *
 * Game thread only.
 */
UCLASS()
class HAPBEATSDK_API UHapbeatDelivery : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/** Command-line switch that starts in Fire mode (until SetDeliveryMode is called). */
	static constexpr const TCHAR* FireCommandLineSwitch = TEXT("HapbeatDeliveryFire");
	static constexpr int32 DefaultCommandRepeat = 2;
	static constexpr int32 MinCommandRepeat = 1;
	static constexpr int32 MaxCommandRepeat = 3;
	static constexpr float DefaultCommandRepeatIntervalMs = 12.0f;
	/** FIRE table format version this SDK reads. */
	static constexpr int32 SupportedFireTableVersion = 1;

	/** Stream unless set, or unless the process was started with -HapbeatDeliveryFire. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Get Delivery Mode (Hapbeat)"))
	static EHapbeatDeliveryMode GetDeliveryMode();

	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Delivery", meta = (DisplayName = "Set Delivery Mode (Hapbeat)"))
	static void SetDeliveryMode(EHapbeatDeliveryMode Mode);

	/**
	 * How many times a FIRE PLAY is sent, all with the same sequence number (the device drops the repeats
	 * of a (sender, seq) it has seen within 500 ms). Clamped to MinCommandRepeat..MaxCommandRepeat; default 2.
	 */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Get Command Repeat (Hapbeat)"))
	static int32 GetCommandRepeat();

	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Delivery", meta = (DisplayName = "Set Command Repeat (Hapbeat)"))
	static void SetCommandRepeat(int32 Count);

	/** Gap between the repeats in milliseconds; default 12. Non-finite = the default, negative = 0. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Get Command Repeat Interval Ms (Hapbeat)"))
	static float GetCommandRepeatIntervalMs();

	UFUNCTION(BlueprintCallable, Category = "Hapbeat|Delivery", meta = (DisplayName = "Set Command Repeat Interval Ms (Hapbeat)"))
	static void SetCommandRepeatIntervalMs(float IntervalMs);

	/** Event id the FIRE table gives Clip (keyed by the clip asset's name); false when the table does not list it. */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Find Fire Event Id (Hapbeat)"))
	static bool FindFireEventId(const UHapbeatClip* Clip, FString& OutEventId);

	/** Clips the FIRE table lists (0 without a table). */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Get Fire Table Count (Hapbeat)"))
	static int32 GetFireTableCount();

	/** Kit the FIRE table names (empty without a table). */
	UFUNCTION(BlueprintPure, Category = "Hapbeat|Delivery", meta = (DisplayName = "Get Fire Table Kit (Hapbeat)"))
	static FString GetFireTableKit();

	/**
	 * The substitution rule: Fire mode, not looping, and Clip in the FIRE table. OutEventId is the event to
	 * PLAY when true.
	 */
	static bool ShouldFire(const UHapbeatClip* Clip, bool bLoop, FString& OutEventId);

	/** Where the FIRE table is read from: <project>/Content/Hapbeat/FireTable/HapbeatFireTable.json. */
	static FString GetFireTablePath();

	/**
	 * Parse a FIRE table. False (with OutError) for anything that is not an object with an integer "version",
	 * an optional string "kit" and an optional object "clips" of strings. The version is not checked here.
	 */
	static bool ParseFireTable(const FString& Json, int32& OutVersion, FString& OutKit,
		TMap<FString, FString>& OutClips, FString& OutError);

	/**
	 * Gain as it is sent, for PLAY and for a stream alike: as given, with no upper limit (1 = the clip's own
	 * level, above 1 louder); NaN, infinity and negative values are 0. One rule for both, so the same entry at
	 * the same gain is as strong played from the Kit as streamed.
	 */
	static float ToSendGain(float Gain);

	/** Command-line rule: the switch is present (case-insensitive). */
	static bool HasFireSwitch(const TCHAR* CommandLine);

	/** Tests: replace the table with Json (nullptr: read the file again on next use). */
	static void SetFireTableForTests(const TCHAR* Json);
	/** Tests: mode undecided again, repeat and interval at their defaults, the table read again on next use. */
	static void ResetForTests();
};
