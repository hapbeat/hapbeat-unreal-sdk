// Copyright (c) 2026 Hapbeat. MIT License.
#include "HapbeatDelivery.h"

#include "HapbeatClip.h"
#include "Dom/JsonObject.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

DEFINE_LOG_CATEGORY_STATIC(LogHapbeatDelivery, Log, All);

namespace HapbeatDeliveryState
{
	// Game-thread state, like the Unity SDK's static fields. The mode is decided on first read so a
	// SetDeliveryMode before it (Demo Session at startup) wins over the command line.
	TOptional<EHapbeatDeliveryMode> Mode;
	int32 CommandRepeat = UHapbeatDelivery::DefaultCommandRepeat;
	float CommandRepeatIntervalMs = UHapbeatDelivery::DefaultCommandRepeatIntervalMs;

	bool bTableLoaded = false;
	FString TableKit;
	TMap<FString, FString> TableClips;

	void LoadTable(const FString& Json, const FString& Source)
	{
		bTableLoaded = true;
		TableKit.Reset();
		TableClips.Reset();
		int32 Version = 0;
		FString Kit, Error;
		TMap<FString, FString> Clips;
		if (!UHapbeatDelivery::ParseFireTable(Json, Version, Kit, Clips, Error))
		{
			UE_LOG(LogHapbeatDelivery, Warning, TEXT("%s could not be read (%s); every clip streams."), *Source, *Error);
			return;
		}
		if (Version != UHapbeatDelivery::SupportedFireTableVersion)
		{
			UE_LOG(LogHapbeatDelivery, Warning, TEXT("%s has version %d; this SDK reads version %d. Every clip streams."),
				*Source, Version, UHapbeatDelivery::SupportedFireTableVersion);
			return;
		}
		TableKit = MoveTemp(Kit);
		TableClips = MoveTemp(Clips);
	}

	void EnsureTable()
	{
		if (bTableLoaded)
		{
			return;
		}
		const FString Path = UHapbeatDelivery::GetFireTablePath();
		FString Json;
		if (!FPaths::FileExists(Path) || !FFileHelper::LoadFileToString(Json, *Path))
		{
			// No table: nothing is on the device, every clip streams.
			bTableLoaded = true;
			TableKit.Reset();
			TableClips.Reset();
			return;
		}
		LoadTable(Json, Path);
		UE_LOG(LogHapbeatDelivery, Log, TEXT("FIRE table: %d clip(s) of Kit '%s'."), TableClips.Num(), *TableKit);
	}
}

EHapbeatDeliveryMode UHapbeatDelivery::GetDeliveryMode()
{
	using namespace HapbeatDeliveryState;
	if (!Mode.IsSet())
	{
		Mode = HasFireSwitch(FCommandLine::Get()) ? EHapbeatDeliveryMode::Fire : EHapbeatDeliveryMode::Stream;
	}
	return Mode.GetValue();
}

void UHapbeatDelivery::SetDeliveryMode(EHapbeatDeliveryMode InMode)
{
	HapbeatDeliveryState::Mode = InMode;
}

int32 UHapbeatDelivery::GetCommandRepeat()
{
	return HapbeatDeliveryState::CommandRepeat;
}

void UHapbeatDelivery::SetCommandRepeat(int32 Count)
{
	HapbeatDeliveryState::CommandRepeat = FMath::Clamp(Count, MinCommandRepeat, MaxCommandRepeat);
}

float UHapbeatDelivery::GetCommandRepeatIntervalMs()
{
	return HapbeatDeliveryState::CommandRepeatIntervalMs;
}

void UHapbeatDelivery::SetCommandRepeatIntervalMs(float IntervalMs)
{
	HapbeatDeliveryState::CommandRepeatIntervalMs = FMath::IsFinite(IntervalMs)
		? FMath::Max(0.0f, IntervalMs)
		: DefaultCommandRepeatIntervalMs;
}

bool UHapbeatDelivery::FindFireEventId(const UHapbeatClip* Clip, FString& OutEventId)
{
	OutEventId.Reset();
	if (Clip == nullptr)
	{
		return false;
	}
	HapbeatDeliveryState::EnsureTable();
	const FString* EventId = HapbeatDeliveryState::TableClips.Find(Clip->GetName());
	if (EventId == nullptr || EventId->IsEmpty())
	{
		return false;
	}
	OutEventId = *EventId;
	return true;
}

int32 UHapbeatDelivery::GetFireTableCount()
{
	HapbeatDeliveryState::EnsureTable();
	return HapbeatDeliveryState::TableClips.Num();
}

FString UHapbeatDelivery::GetFireTableKit()
{
	HapbeatDeliveryState::EnsureTable();
	return HapbeatDeliveryState::TableKit;
}

bool UHapbeatDelivery::ShouldFire(const UHapbeatClip* Clip, bool bLoop, FString& OutEventId)
{
	OutEventId.Reset();
	if (bLoop || GetDeliveryMode() != EHapbeatDeliveryMode::Fire)
	{
		return false;
	}
	return FindFireEventId(Clip, OutEventId);
}

FString UHapbeatDelivery::GetFireTablePath()
{
	return FPaths::Combine(FPaths::ProjectContentDir(), TEXT("Hapbeat/FireTable/HapbeatFireTable.json"));
}

bool UHapbeatDelivery::ParseFireTable(const FString& Json, int32& OutVersion, FString& OutKit,
	TMap<FString, FString>& OutClips, FString& OutError)
{
	OutVersion = 0;
	OutKit.Reset();
	OutClips.Reset();
	OutError.Reset();

	TSharedPtr<FJsonObject> Root;
	const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Json);
	if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
	{
		OutError = TEXT("the top level is not a JSON object");
		return false;
	}

	double Version = 0.0;
	const TSharedPtr<FJsonValue> VersionValue = Root->TryGetField(TEXT("version"));
	if (!VersionValue.IsValid() || VersionValue->Type != EJson::Number || !VersionValue->TryGetNumber(Version)
		|| Version != FMath::FloorToDouble(Version))
	{
		OutError = TEXT("\"version\" is missing or not an integer");
		return false;
	}
	OutVersion = static_cast<int32>(Version);

	if (const TSharedPtr<FJsonValue> KitValue = Root->TryGetField(TEXT("kit")); KitValue.IsValid() && KitValue->Type != EJson::Null)
	{
		if (KitValue->Type != EJson::String)
		{
			OutError = TEXT("\"kit\" is not a string");
			return false;
		}
		OutKit = KitValue->AsString();
	}

	if (const TSharedPtr<FJsonValue> ClipsValue = Root->TryGetField(TEXT("clips")); ClipsValue.IsValid())
	{
		if (ClipsValue->Type != EJson::Object)
		{
			OutError = TEXT("\"clips\" is not an object");
			return false;
		}
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : ClipsValue->AsObject()->Values)
		{
			if (!Pair.Value.IsValid() || Pair.Value->Type != EJson::String)
			{
				OutError = FString::Printf(TEXT("\"clips\".\"%s\" is not a string"), *Pair.Key);
				OutClips.Reset();
				return false;
			}
			OutClips.Add(Pair.Key, Pair.Value->AsString());
		}
	}
	return true;
}

float UHapbeatDelivery::ToSendGain(float Gain)
{
	return FMath::IsFinite(Gain) && Gain > 0.0f ? Gain : 0.0f;
}

bool UHapbeatDelivery::HasFireSwitch(const TCHAR* CommandLine)
{
	// FParse::Param compares case-insensitively, like Unity's OrdinalIgnoreCase flag match.
	return CommandLine != nullptr && FParse::Param(CommandLine, FireCommandLineSwitch);
}

void UHapbeatDelivery::SetFireTableForTests(const TCHAR* Json)
{
	using namespace HapbeatDeliveryState;
	if (Json == nullptr)
	{
		bTableLoaded = false;
		TableKit.Reset();
		TableClips.Reset();
		return;
	}
	LoadTable(Json, TEXT("test table"));
}

void UHapbeatDelivery::ResetForTests()
{
	using namespace HapbeatDeliveryState;
	Mode.Reset();
	CommandRepeat = DefaultCommandRepeat;
	CommandRepeatIntervalMs = DefaultCommandRepeatIntervalMs;
	SetFireTableForTests(nullptr);
}
