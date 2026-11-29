// Copyright (c) 2026 Hapbeat. MIT License.
//
// Fire delivery (UHapbeatDelivery): the FIRE table, the substitution rule, the
// PLAY that replaces a listed one-shot stream and its same-seq repeats. Every
// test here is in-memory: no socket is opened and nothing is sent.
#include "HapbeatClip.h"
#include "HapbeatDelivery.h"
#include "HapbeatProtocol.h"
#include "HapbeatStreamPlayback.h"
#include "HapbeatSubsystem.h"
#include "Containers/Ticker.h"
#include "Engine/GameInstance.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#include <limits>

#if WITH_DEV_AUTOMATION_TESTS

// Named (not anonymous) so a unity build cannot collide with another test file's helpers.
namespace HapbeatFireDeliveryTest
{
	UHapbeatClip* MakeClip(const TCHAR* BaseName)
	{
		const FName Name = MakeUniqueObjectName(GetTransientPackage(), UHapbeatClip::StaticClass(), FName(BaseName));
		UHapbeatClip* Clip = NewObject<UHapbeatClip>(GetTransientPackage(), Name);
		Clip->SampleRate = 16000;
		Clip->NumChannels = 1;
		Clip->Pcm16.SetNumZeroed(160 * 2);
		return Clip;
	}

	FString TableFor(const UHapbeatClip* Clip, const TCHAR* EventId)
	{
		return FString::Printf(TEXT("{\"version\":1,\"kit\":\"test-kit\",\"clips\":{\"%s\":\"%s\"}}"), *Clip->GetName(), EventId);
	}

	uint16 SeqOf(const TArray<uint8>& Packet)
	{
		return Packet.Num() >= 6 ? static_cast<uint16>(Packet[4] | (Packet[5] << 8)) : 0;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHapbeatFireTableParseTest,
	"Hapbeat.Delivery.FireTableParse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FHapbeatFireTableParseTest::RunTest(const FString& Parameters)
{
	int32 Version = 0;
	FString Kit, Error;
	TMap<FString, FString> Clips;
	TestTrue(TEXT("valid table"), UHapbeatDelivery::ParseFireTable(
		TEXT("{\"version\":1,\"kit\":\"trex-fire-kit\",\"clips\":{\"HC_roar\":\"trex-fire-kit.roar\"}}"), Version, Kit, Clips, Error));
	TestEqual(TEXT("version"), Version, 1);
	TestEqual(TEXT("kit"), Kit, FString(TEXT("trex-fire-kit")));
	TestEqual(TEXT("one clip"), Clips.Num(), 1);
	TestEqual(TEXT("event id"), Clips.FindRef(TEXT("HC_roar")), FString(TEXT("trex-fire-kit.roar")));

	TestTrue(TEXT("no kit, no clips"), UHapbeatDelivery::ParseFireTable(TEXT("{\"version\":1}"), Version, Kit, Clips, Error));
	TestEqual(TEXT("empty"), Clips.Num(), 0);
	TestFalse(TEXT("no version"), UHapbeatDelivery::ParseFireTable(TEXT("{\"clips\":{}}"), Version, Kit, Clips, Error));
	TestFalse(TEXT("fractional version"), UHapbeatDelivery::ParseFireTable(TEXT("{\"version\":1.5}"), Version, Kit, Clips, Error));
	TestFalse(TEXT("kit not a string"), UHapbeatDelivery::ParseFireTable(TEXT("{\"version\":1,\"kit\":3}"), Version, Kit, Clips, Error));
	TestFalse(TEXT("clips not an object"), UHapbeatDelivery::ParseFireTable(TEXT("{\"version\":1,\"clips\":[]}"), Version, Kit, Clips, Error));
	TestFalse(TEXT("event id not a string"), UHapbeatDelivery::ParseFireTable(TEXT("{\"version\":1,\"clips\":{\"a\":1}}"), Version, Kit, Clips, Error));
	TestEqual(TEXT("a rejected table has no clips"), Clips.Num(), 0);
	TestFalse(TEXT("not JSON"), UHapbeatDelivery::ParseFireTable(TEXT("nope"), Version, Kit, Clips, Error));

	// Loaded tables: another version or a broken file leaves the table empty (every clip streams).
	UHapbeatDelivery::ResetForTests();
	UHapbeatDelivery::SetFireTableForTests(TEXT("{\"version\":2,\"clips\":{\"a\":\"k.a\"}}"));
	TestEqual(TEXT("version 2 is not read"), UHapbeatDelivery::GetFireTableCount(), 0);
	UHapbeatDelivery::SetFireTableForTests(TEXT("{\"version\":1,\"kit\":\"k\",\"clips\":{\"a\":\"k.a\",\"b\":\"k.b\"}}"));
	TestEqual(TEXT("two clips"), UHapbeatDelivery::GetFireTableCount(), 2);
	TestEqual(TEXT("kit"), UHapbeatDelivery::GetFireTableKit(), FString(TEXT("k")));
	UHapbeatDelivery::ResetForTests();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHapbeatFireDeliveryRuleTest,
	"Hapbeat.Delivery.Rule",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FHapbeatFireDeliveryRuleTest::RunTest(const FString& Parameters)
{
	using namespace HapbeatFireDeliveryTest;
	UHapbeatDelivery::ResetForTests();
	TestTrue(TEXT("switch"), UHapbeatDelivery::HasFireSwitch(TEXT("Game -HapbeatDeliveryFire -NoSound")));
	TestTrue(TEXT("switch, any case"), UHapbeatDelivery::HasFireSwitch(TEXT("-hapbeatdeliveryfire")));
	TestFalse(TEXT("no switch"), UHapbeatDelivery::HasFireSwitch(TEXT("-HapbeatNoNetwork")));

	UHapbeatClip* Listed = MakeClip(TEXT("HC_fire_rule_listed"));
	UHapbeatClip* Other = MakeClip(TEXT("HC_fire_rule_other"));
	UHapbeatDelivery::SetFireTableForTests(*TableFor(Listed, TEXT("test-kit.listed")));
	FString EventId;

	UHapbeatDelivery::SetDeliveryMode(EHapbeatDeliveryMode::Stream);
	TestFalse(TEXT("stream mode streams"), UHapbeatDelivery::ShouldFire(Listed, false, EventId));
	UHapbeatDelivery::SetDeliveryMode(EHapbeatDeliveryMode::Fire);
	TestTrue(TEXT("fire mode, one-shot, listed"), UHapbeatDelivery::ShouldFire(Listed, false, EventId));
	TestEqual(TEXT("event id"), EventId, FString(TEXT("test-kit.listed")));
	TestFalse(TEXT("a loop is never replaced"), UHapbeatDelivery::ShouldFire(Listed, true, EventId));
	TestTrue(TEXT("no event id for a loop"), EventId.IsEmpty());
	TestFalse(TEXT("a clip not in the table streams"), UHapbeatDelivery::ShouldFire(Other, false, EventId));
	TestFalse(TEXT("no clip"), UHapbeatDelivery::ShouldFire(nullptr, false, EventId));

	UHapbeatDelivery::SetCommandRepeat(0);
	TestEqual(TEXT("repeat at least 1"), UHapbeatDelivery::GetCommandRepeat(), 1);
	UHapbeatDelivery::SetCommandRepeat(9);
	TestEqual(TEXT("repeat at most 3"), UHapbeatDelivery::GetCommandRepeat(), 3);
	UHapbeatDelivery::SetCommandRepeatIntervalMs(std::numeric_limits<float>::quiet_NaN());
	TestEqual(TEXT("non-finite interval = default"), UHapbeatDelivery::GetCommandRepeatIntervalMs(), UHapbeatDelivery::DefaultCommandRepeatIntervalMs);
	UHapbeatDelivery::SetCommandRepeatIntervalMs(-5.0f);
	TestEqual(TEXT("negative interval = 0"), UHapbeatDelivery::GetCommandRepeatIntervalMs(), 0.0f);
	UHapbeatDelivery::ResetForTests();
	TestEqual(TEXT("default repeat"), UHapbeatDelivery::GetCommandRepeat(), 2);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHapbeatFireDeliveryTest,
	"Hapbeat.Delivery.StreamClipSendsPlay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FHapbeatFireDeliveryTest::RunTest(const FString& Parameters)
{
	using namespace HapbeatFireDeliveryTest;
	UHapbeatDelivery::ResetForTests();
	UGameInstance* GameInstance = NewObject<UGameInstance>();
	UHapbeatSubsystem* Sub = NewObject<UHapbeatSubsystem>(GameInstance);
	TArray<TArray<uint8>> Packets;
	TArray<FString> Targets;
	Sub->CommandPacketSinkForAutomationTest = [&Packets, &Targets](const TArray<uint8>& Packet, const FString& Target)
	{
		Packets.Add(Packet);
		Targets.Add(Target);
	};

	UHapbeatClip* Clip = MakeClip(TEXT("HC_fire_delivery_one_shot"));
	UHapbeatDelivery::SetFireTableForTests(*TableFor(Clip, TEXT("test-kit.one_shot")));
	UHapbeatDelivery::SetDeliveryMode(EHapbeatDeliveryMode::Fire);
	UHapbeatDelivery::SetCommandRepeatIntervalMs(0.0f);

	// Baseline 1.5 x modulator 1: above 1 and sent as it is (no 0..1 cap), with the pan the stream would use.
	const FString Target = TEXT("*/pos_neck");
	UHapbeatStreamPlayback* Handle = Sub->StreamClip(Clip, 1.5f, 1.0f, Target, false, 0.4f);
	TestNotNull(TEXT("a handle is returned"), Handle);
	if (Handle == nullptr)
	{
		return false;
	}
	TestTrue(TEXT("the handle has finished"), Handle->IsStopped());
	TestFalse(TEXT("the handle is not active"), Handle->IsActive());
	TestEqual(TEXT("nothing streams"), Sub->StreamSources.Num(), 0);
	TestEqual(TEXT("the first PLAY goes out at once"), Packets.Num(), 1);

	FTSTicker::GetCoreTicker().Tick(1.0f);
	TestEqual(TEXT("the repeat goes out on the next tick"), Packets.Num(), 2);
	FTSTicker::GetCoreTicker().Tick(1.0f);
	TestEqual(TEXT("two copies by default"), Packets.Num(), 2);
	if (Packets.Num() == 2)
	{
		TestEqual(TEXT("the repeat is the same packet (same seq)"), Packets[1], Packets[0]);
		const TArray<uint8> Expected = FHapbeatProtocol::BuildPlay(SeqOf(Packets[0]), TEXT("test-kit.one_shot"), Target, 0, 1.5f, 0.4f);
		TestEqual(TEXT("PLAY: table event, gain 1.5, pan 0.4, the target"), Packets[0], Expected);
		TestEqual(TEXT("sent to the target"), Targets[0], Target);
	}

	// Writes on the finished handle change nothing.
	Handle->ApplyGainModulation(0.2f);
	Handle->SetPan(-1.0f);
	Handle->SetPlaybackRate(2.0f);
	FTSTicker::GetCoreTicker().Tick(1.0f);
	TestEqual(TEXT("handle writes send nothing"), Packets.Num(), 2);

	// One copy when the repeat is 1; a new PLAY takes a new seq.
	Packets.Reset();
	UHapbeatDelivery::SetCommandRepeat(1);
	Sub->StreamClip(Clip, 1.0f, 1.0f, Target, false, 0.0f);
	FTSTicker::GetCoreTicker().Tick(1.0f);
	TestEqual(TEXT("one copy"), Packets.Num(), 1);

	// A loop in Fire mode is not replaced; nor is anything in Stream mode.
	Packets.Reset();
	UHapbeatStreamPlayback* LoopHandle = NewObject<UHapbeatStreamPlayback>(Sub);
	LoopHandle->Init(1.0f, 1.0f);
	TestFalse(TEXT("loop streams"), Sub->TryFireInsteadOfStream(Clip, LoopHandle, Target, true));
	UHapbeatDelivery::SetDeliveryMode(EHapbeatDeliveryMode::Stream);
	UHapbeatStreamPlayback* StreamHandle = NewObject<UHapbeatStreamPlayback>(Sub);
	StreamHandle->Init(1.0f, 1.0f);
	TestFalse(TEXT("stream mode streams"), Sub->TryFireInsteadOfStream(Clip, StreamHandle, Target, false));
	TestEqual(TEXT("no PLAY for either"), Packets.Num(), 0);
	TestFalse(TEXT("the loop handle is not stopped"), LoopHandle->IsStopped());

	// Play(): gain above 1 kept, non-finite / negative sent as 0.
	Packets.Reset();
	Sub->Play(TEXT("test-kit.one_shot"), 2.5f, Target, 0.0f);
	Sub->Play(TEXT("test-kit.one_shot"), std::numeric_limits<float>::quiet_NaN(), Target, 0.0f);
	Sub->Play(TEXT("test-kit.one_shot"), -1.0f, Target, 0.0f);
	if (TestEqual(TEXT("three PLAYs"), Packets.Num(), 3))
	{
		TestEqual(TEXT("gain 2.5 kept"), Packets[0], FHapbeatProtocol::BuildPlay(SeqOf(Packets[0]), TEXT("test-kit.one_shot"), Target, 0, 2.5f, 0.0f));
		TestEqual(TEXT("NaN is 0"), Packets[1], FHapbeatProtocol::BuildPlay(SeqOf(Packets[1]), TEXT("test-kit.one_shot"), Target, 0, 0.0f, 0.0f));
		TestEqual(TEXT("negative is 0"), Packets[2], FHapbeatProtocol::BuildPlay(SeqOf(Packets[2]), TEXT("test-kit.one_shot"), Target, 0, 0.0f, 0.0f));
	}

	// A stream's gain follows the same rule: no upper limit, non-finite / negative = 0.
	UHapbeatStreamPlayback* Gains = NewObject<UHapbeatStreamPlayback>(Sub);
	Gains->Init(2.0f, 1.5f);
	TestEqual(TEXT("stream gain 3 kept"), Gains->GetGain(), 3.0f);
	Gains->ApplyGainModulation(2.5f);
	TestEqual(TEXT("modulated stream gain 5 kept"), Gains->GetGain(), 5.0f);
	Gains->ApplyGainModulation(std::numeric_limits<float>::quiet_NaN());
	TestEqual(TEXT("NaN stream gain is 0"), Gains->GetGain(), 0.0f);
	Gains->ApplyGainModulation(-1.0f);
	TestEqual(TEXT("negative stream gain is 0"), Gains->GetGain(), 0.0f);

	Sub->CommandPacketSinkForAutomationTest = nullptr;
	UHapbeatDelivery::ResetForTests();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
