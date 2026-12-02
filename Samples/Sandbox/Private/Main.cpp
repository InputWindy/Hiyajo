#include <Archive/IArchive.h>
#include <Asset/IAsset.h>
#include <FileWatch/IFileWatch.h>
#include <Reflect/IReflect.h>
#include <StandardAssets/StandardAssets.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <IScoringService.h>
#include <Math/IMath.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <Transaction/ITransaction.h>
#include <UI/IUI.h>
#include <VFS/IVFS.h>
#include <ECS/EntityQuery.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include "MiniEngine.h"

#if defined(_WIN32)
#	include <malloc.h> // _aligned_malloc / _aligned_free: the TEST backend must bypass FMemory
#else
#	include <cstdlib>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

// ── Step 3.0 custom components ───────────────────────────────────────────────────────────────────
// Deliberately NOT the standard components: they prove `World.dll` is 100% business-agnostic (it
// never saw these types at compile time). Zero-byte tag structs are first-class components.
// Declared at global scope so `Maho::TypeSpelling<T>()` yields a stable, collision-free token name.

struct FCustomPos
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

struct FCustomVel
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

struct FCustomHealth
{
	float Hp = 0.0f;
};

struct FEnemyTag
{
};

struct FDisabledTag
{
};

struct FBossTag
{
};

/// @brief Only ever used by the "ledger token BEFORE registration" regression: it must never be
///        registered anywhere before that assertion runs, so the placeholder path is really exercised.
struct FCustomTokenFirst
{
	float A = 0.0f;
	float B = 0.0f;
	float C = 0.0f;
	float D = 0.0f;
};

static_assert(std::is_trivially_copyable_v<FCustomPos> && std::is_trivially_copyable_v<FCustomVel>
		&& std::is_trivially_copyable_v<FCustomHealth>
		&& std::is_empty_v<FEnemyTag> && std::is_empty_v<FDisabledTag> && std::is_empty_v<FBossTag>
		&& std::is_trivially_copyable_v<FCustomTokenFirst>,
	"The custom ECS components must satisfy CComponent (trivially copyable POD; tags are empty)");

// ── M3.5: a BRAND-NEW asset type that `Asset.dll` has never seen ────────────────────────────────
//
// This is the entire point of the generic codec layer: the struct AND its byte format live HERE, in the
// test executable, and the `TAssetCodec<T>` specialization below plugs that type into the asynchronous
// import / export pipeline without touching a single line of the plugin. `Asset.dll` only ever holds an
// opaque `std::shared_ptr<const void>` whose deleter was instantiated in THIS module -- which is exactly
// why the test releases every asset before `UninstallAll` (see the unload-order `@warning` in
// `Asset/IAsset.h`).
struct FCustomLevelManifest
{
	std::string        Title;
	int                Seed = 0;
	std::vector<float> Weights;
};

namespace Maho
{

/// @brief The on-disk format of `FCustomLevelManifest`: `"MLMF" | version | title | seed | weights`.
///
/// The format is deliberately little-endian binary: it proves the codec really owns the bytes (a text
/// format could accidentally be produced by someone else's encoder) and it round-trips floats bit for
/// bit through `memcpy`, so the field comparison below is exact rather than approximate.
template <>
struct TAssetCodec<::FCustomLevelManifest>
{
	static constexpr std::uint32_t KVersion = 1;
	static constexpr std::size_t   KMagicBytes = 4;

	[[nodiscard]] static bool ReadU32(std::span<const std::byte> Bytes, std::size_t& Cursor,
		std::uint32_t& OutValue) noexcept
	{
		if (Cursor + 4u > Bytes.size())
		{
			return false;
		}
		OutValue = static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 0u]))
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 1u])) << 8)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 2u])) << 16)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 3u])) << 24);
		Cursor += 4u;
		return true;
	}

	static void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
	{
		for (int Shift = 0; Shift < 32; Shift += 8)
		{
			Out.push_back(static_cast<std::byte>((Value >> Shift) & 0xFFu));
		}
	}

	static bool Decode(std::span<const std::byte> Bytes, ::FCustomLevelManifest& Out)
	{
		Out = ::FCustomLevelManifest{};
		if (Bytes.size() < KMagicBytes + 4u)
		{
			return false;
		}
		const std::string_view Magic(reinterpret_cast<const char*>(Bytes.data()), KMagicBytes);
		if (Magic != "MLMF")
		{
			return false;
		}

		std::size_t   Cursor  = KMagicBytes;
		std::uint32_t Version = 0;
		if (!ReadU32(Bytes, Cursor, Version) || Version != KVersion)
		{
			return false;
		}

		std::uint32_t TitleLength = 0;
		if (!ReadU32(Bytes, Cursor, TitleLength)
			|| static_cast<std::size_t>(TitleLength) > Bytes.size() - Cursor)
		{
			return false;
		}
		Out.Title.assign(reinterpret_cast<const char*>(Bytes.data()) + Cursor,
			static_cast<std::size_t>(TitleLength));
		Cursor += TitleLength;

		std::uint32_t Seed = 0;
		if (!ReadU32(Bytes, Cursor, Seed))
		{
			return false;
		}
		Out.Seed = static_cast<int>(Seed);

		std::uint32_t Count = 0;
		if (!ReadU32(Bytes, Cursor, Count)
			|| static_cast<std::size_t>(Count) > (Bytes.size() - Cursor) / 4u)
		{
			return false;
		}
		Out.Weights.resize(static_cast<std::size_t>(Count));
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			std::uint32_t Bits = 0;
			if (!ReadU32(Bytes, Cursor, Bits))
			{
				return false;
			}
			static_assert(sizeof(float) == sizeof(std::uint32_t), "IEEE-754 binary32 is required");
			float Value = 0.0f;
			std::memcpy(&Value, &Bits, sizeof(float));
			Out.Weights[Index] = Value;
		}
		return true;
	}

	static bool Encode(const ::FCustomLevelManifest& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (Asset.Title.size() > 0xFFFFFFFFu || Asset.Weights.size() > 0xFFFFFFFFu)
		{
			return false;
		}

		Out.reserve(16u + Asset.Title.size() + (Asset.Weights.size() * 4u));
		for (const char Character : std::string_view("MLMF"))
		{
			Out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		AppendU32(Out, KVersion);
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Title.size()));
		for (const char Character : Asset.Title)
		{
			Out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Seed));
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Weights.size()));
		for (const float Value : Asset.Weights)
		{
			std::uint32_t Bits = 0;
			std::memcpy(&Bits, &Value, sizeof(float));
			AppendU32(Out, Bits);
		}
		return !Out.empty();
	}
};

} // namespace Maho

// ── M4 Step 4.4: two BRAND-NEW asset types for the central-resource-manager test ────────────────
//
// They are deliberately NOT the standard types and NOT the procedural codecs: the Hub test installs
// `Asset.dll` ALONE (no StandardAssets, no Render, no RHI) and publishes these two codecs at RUNTIME
// through `IAssetService::RegisterAssetType<T>()`. Everything the loader then does -- the dependency
// closure walk, the reference counting, the hot reload -- runs against a type the plugin has never
// heard of, which is the whole point of the runtime codec registry.
//
// A LEAF carries a value; a GROUP carries nothing but its own tag. The dependency EDGES are not in the
// payload at all: they live in the `.masset` container header, which is exactly how a real prefab
// references its meshes and materials without the loader ever parsing the payload to find them.
struct FHubLeafAsset
{
	std::string   Tag;
	std::uint32_t Value = 0;
};

struct FHubGroupAsset
{
	std::string Tag;
};

namespace Maho
{

/// @brief `TAssetCodec<FHubLeafAsset>`: `Tag(u32+bytes) | Value(u32)` in the container payload.
template <>
struct TAssetCodec<::FHubLeafAsset>
{
	static constexpr std::string_view KTypeName = "FHubLeafAsset";

	static bool Decode(std::span<const std::byte> Bytes, ::FHubLeafAsset& Out)
	{
		Out = ::FHubLeafAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);
		return Reader.ReadString(Out.Tag) && Reader.ReadU32(Out.Value);
	}

	static bool Encode(const ::FHubLeafAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	static bool EncodePayload(const ::FHubLeafAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		AssetContainerDetail::AppendString(Out, Asset.Tag);
		AssetContainerDetail::AppendU32(Out, Asset.Value);
		return true;
	}
};

/// @brief `TAssetCodec<FHubGroupAsset>`: just a tag -- a group's identity is the header, not the bytes.
template <>
struct TAssetCodec<::FHubGroupAsset>
{
	static constexpr std::string_view KTypeName = "FHubGroupAsset";

	static bool Decode(std::span<const std::byte> Bytes, ::FHubGroupAsset& Out)
	{
		Out = ::FHubGroupAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);
		return Reader.ReadString(Out.Tag);
	}

	static bool Encode(const ::FHubGroupAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	static bool EncodePayload(const ::FHubGroupAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		AssetContainerDetail::AppendString(Out, Asset.Tag);
		return true;
	}
};

} // namespace Maho

namespace
{

int GChecks   = 0;
int GFailures = 0;

void Expect(bool bCond, const char* Label)
{
	++GChecks;
	if (!bCond)
	{
		++GFailures;
		std::fprintf(stderr, "[FAIL] %s\n", Label);
	}
}

struct FSnapshotPayload
{
	int Value = 0;
};

} // namespace

namespace Maho
{
template <>
struct TAccessOrdering<FSnapshotPayload, void>
{
	static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
};
} // namespace Maho

namespace
{

// 1. Standalone FThreadedServer affinity + re-entrant Invoke<R>() + move-only capture
void TestThreadedServerAffinityAndInvoke()
{
	Maho::FThreadedServer Server("PlatformTest");
	Expect(Server.Initialize(), "FThreadedServer initializes independently of FWorkerPool");

	std::thread::id ServerTid{};
	std::atomic<bool> bAllPinned{ true };
	std::atomic<int>  RanCount{ 0 };

	for (int I = 0; I < 16; ++I)
	{
		auto Token = std::make_unique<int>(I); // move-only capture verified via TUniqueFunction
		Server.Post([&, Owned = std::move(Token)]()
		{
			(void)*Owned;
			const auto Now = std::this_thread::get_id();
			if (ServerTid == std::thread::id{})
			{
				ServerTid = Now;
			}
			else if (ServerTid != Now)
			{
				bAllPinned.store(false);
			}
			if (!Server.IsServerThread())
			{
				bAllPinned.store(false);
			}
			RanCount.fetch_add(1);
		});
	}
	Server.Flush();
	Expect(RanCount.load() == 16 && bAllPinned.load(),
		"FThreadedServer runs every move-only task on one dedicated thread");

	const int Value = Server.Invoke([&]() -> int
	{
		const int Nested = Server.Invoke([]() -> int { return 40; });
		return Nested + 2;
	});
	Expect(Value == 42, "FThreadedServer::Invoke supports re-entrant synchronous return values");

	Server.Shutdown();
	Expect(!Server.IsRunning(), "FThreadedServer stops cleanly");
}

// 2. Decentralized FTaskGraph stress test + early capture destruction + move-only + 1-worker nested Wait
void TestDecentralizedTaskGraphStress()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskGraph  Graph(Pool);

	// 2a. Verify closure captures are destroyed BEFORE Wait() returns (anti-UAF before FreeLibrary)
	{
		std::atomic<bool> bDestroyedBeforeWaitReturned{ false };
		struct FDestroyProbe
		{
			std::atomic<bool>* Flag = nullptr;
			FDestroyProbe(std::atomic<bool>* F) : Flag(F) {}
			FDestroyProbe(const FDestroyProbe&) = delete;
			FDestroyProbe(FDestroyProbe&& Other) noexcept : Flag(Other.Flag) { Other.Flag = nullptr; }
			~FDestroyProbe()
			{
				if (Flag != nullptr)
				{
					Flag->store(true, std::memory_order_release);
				}
			}
		};

		const Maho::FTaskHandle H = Graph.Submit([Probe = FDestroyProbe(&bDestroyedBeforeWaitReturned)]() {});
		Graph.Wait(H);
		Expect(bDestroyedBeforeWaitReturned.load(std::memory_order_acquire),
			"Closure captures are guaranteed destroyed BEFORE Wait() returns");
	}

	// 2b. Deep 200-node chain (tail-call continuation loop)
	constexpr int KChainLen = 200;
	int ChainAcc = 0;
	Maho::FTaskHandle Prev{};
	for (int I = 0; I < KChainLen; ++I)
	{
		Maho::FTaskHandle Preds[1] = { Prev };
		Prev = Graph.Submit(
			[&ChainAcc, I]()
			{
				if (ChainAcc == I)
				{
					ChainAcc = I + 1;
				}
			},
			Prev.IsValid() ? std::span<const Maho::FTaskHandle>{ Preds, 1 } : std::span<const Maho::FTaskHandle>{},
			"ChainNode");
	}
	Graph.Wait(Prev);
	Expect(ChainAcc == KChainLen && Graph.IsCompleted(Prev),
		"Decentralized FTaskGraph executes 200-node strict chain in exact order");

	// 2c. 40 rounds x 64-wide fan-out/fan-in ABA recycling stress
	constexpr int KRounds = 40;
	constexpr int KWidth  = 64;
	bool bAllRoundsExact = true;

	for (int Round = 0; Round < KRounds; ++Round)
	{
		std::atomic<int> Sum{ 0 };
		std::vector<Maho::FTaskHandle> Layer;
		Layer.reserve(KWidth);

		for (int W = 0; W < KWidth; ++W)
		{
			Layer.push_back(Graph.Submit([&Sum, W]()
			{
				Sum.fetch_add(W + 1, std::memory_order_relaxed);
			}));
		}

		int ObservedAtJoin = -1;
		const Maho::FTaskHandle Join = Graph.Submit(
			[&Sum, &ObservedAtJoin]()
			{
				ObservedAtJoin = Sum.load(std::memory_order_acquire);
			},
			Layer);

		Graph.Wait(Join);
		const int Expected = (KWidth * (KWidth + 1)) / 2;
		if (ObservedAtJoin != Expected)
		{
			bAllRoundsExact = false;
			break;
		}
	}

	// A node's completion is published in three separate steps by design: its closure is destroyed,
	// then its Generation advances (observable by Wait(Handle)), then Outstanding drops. Wait(Join)
	// therefore does NOT imply a zero outstanding count, so quiescence needs the full fence here.
	Graph.Wait();

	Expect(bAllRoundsExact && Graph.GetOutstandingCount() == 0,
		"40 rounds x 64-wide fan-out/fan-in passed with zero lost wakeups or ABA glitches");

	// 2d. Nested Wait() inside a single-worker pool (verifies work-helping avoids deadlock)
	Maho::FWorkerPool SinglePool(1);
	Maho::FTaskGraph  SingleGraph(SinglePool);
	int InnerResult = 0;
	const Maho::FTaskHandle Outer = SingleGraph.Submit([&]()
	{
		const Maho::FTaskHandle Inner = SingleGraph.Submit([&]() { InnerResult = 99; });
		SingleGraph.Wait(Inner);
	});
	SingleGraph.Wait(Outer);
	Expect(InnerResult == 99, "Work-helping Wait() avoids deadlock even with 1 worker thread");
}

// 3. AccessLedger RAW / WAW / WAR / Snapshot / Byte-Interval Span<->Element Aliasing / GC
void TestAccessLedgerSpanAliasingAndGC()
{
	Maho::FMemoryAccessLedger Ledger(2);
	std::array<int, 8> Arr{};
	FSnapshotPayload Snap{};

	const Maho::FTaskHandle H1{ 1, 1 };
	const Maho::FTaskHandle H2{ 2, 1 };
	const Maho::FTaskHandle H3{ 3, 1 };
	const Maho::FTaskHandle H4{ 4, 1 };
	const Maho::FTaskHandle H5{ 5, 1 };
	const Maho::FTaskHandle H6{ 6, 1 };

	// Point write on Arr[3], then full ReadSpan on Arr -> MUST catch overlap (H2 waits for H1)!
	const auto PointW3    = Maho::Write(Arr[3]).ToClaim();
	const auto PointW0    = Maho::Write(Arr[0]).ToClaim();
	const auto SpanRAll   = Maho::ReadSpan(Arr).ToClaim();
	const auto SpanRLo    = Maho::ReadSpan(std::span{ Arr }.subspan(0, 3)).ToClaim(); // [0, 3) disjoint from [3]
	const auto SpanWAll   = Maho::WriteSpan(Arr).ToClaim();

	Expect(Ledger.Record(H1, 1, std::span{ &PointW3, 1 }).empty(),
		"Point write on Arr[3] has no initial predecessor");

	// Disjoint slice [0, 3) has ZERO false edge against Arr[3]
	Expect(Ledger.Record(H2, 1, std::span{ &SpanRLo, 1 }).empty(),
		"Disjoint ReadSpan [0..3) has zero false dependency on Write(Arr[3])");

	// Whole-array ReadSpan [0, 8) overlaps Arr[3] -> MUST wait for H1!
	auto PredSpanAll = Ledger.Record(H3, 1, std::span{ &SpanRAll, 1 });
	Expect(PredSpanAll.size() == 1 && PredSpanAll[0] == H1,
		"Whole-array ReadSpan automatically detects overlap with single-element Write(Arr[3])");

	// Whole-array WriteSpan [0, 8) waits for H1 (WAW), H2 (WAR [0..3)), and H3 (WAR [0..8))
	auto PredWriteAll = Ledger.Record(H4, 1, std::span{ &SpanWAll, 1 });
	Expect(PredWriteAll.size() == 3,
		"Whole-array WriteSpan waits for all overlapping point & span readers/writers");

	// Subsequent single-element Write(Arr[0]) MUST wait for the whole-array WriteSpan H4!
	auto PredPoint0 = Ledger.Record(H5, 1, std::span{ &PointW0, 1 });
	Expect(PredPoint0.size() == 1 && PredPoint0[0] == H4,
		"Single-element Write(Arr[0]) automatically waits for prior whole-array WriteSpan");

	// Snapshot skips Write -> Read
	const auto SnapW = Maho::Write(Snap).ToClaim();
	const auto SnapR = Maho::Read(Snap).ToClaim();
	(void)Ledger.Record(Maho::FTaskHandle{ 10, 1 }, 1, std::span{ &SnapW, 1 });
	Expect(Ledger.Record(Maho::FTaskHandle{ 11, 1 }, 1, std::span{ &SnapR, 1 }).empty(),
		"Snapshot ordering skips Write->Read dependency");

	// Transient/short-lived objects GC
	{
		std::vector<std::unique_ptr<int>> Transients;
		for (int I = 0; I < 100; ++I)
		{
			Transients.push_back(std::make_unique<int>(I));
			const auto Claim = Maho::Write(*Transients.back()).ToClaim();
			(void)Ledger.Record(Maho::FTaskHandle{ static_cast<std::uint32_t>(100 + I), 1 }, 1,
				std::span{ &Claim, 1 });
		}
	}
	Expect(Ledger.TrackedSlotCount() >= 100, "Transient objects entered ledger at Frame 1");

	const std::size_t Reclaimed = Ledger.CollectExpiredSlots(3);
	Expect(Reclaimed >= 100 && Ledger.TrackedSlotCount() == 0,
		"CollectExpiredSlots reclaims 100% of dead point & range slots (zero map leak)");

	Expect(Ledger.Record(H6, 3, std::span{ &SpanRAll, 1 }).empty(),
		"GC'd ledger emits zero stale edges at Frame 3");
}

// 4. Chunked ParallelFor (10,000 elements, GrainSize=256) + downstream Span/Element dependency + TaskTrace
void TestChunkedParallelForAndTrace()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	auto& Trace = Maho::GetTaskTrace();
	Trace.Clear();
	Trace.SetEnabled(true);

	constexpr std::size_t KCount = 10000;
	std::vector<int> Values(KCount, 1);
	std::int64_t TotalSum = 0;
	int Element5000Read = 0;

	(void)System.Advance(1);

	// 10,000 elements -> 40 chunks (GrainSize=256) + 1 Join node -> only 1 range slot in ledger!
	(void)System.ParallelFor("Double10k", KCount, 256, [&](Maho::FTaskBuilder& B)
	{
		auto Span = B.WriteSpan(Values);
		return [Span](std::size_t Begin, std::size_t End)
		{
			for (std::size_t I = Begin; I < End; ++I)
			{
				Span[I] = static_cast<int>((I + 1) * 2);
			}
		};
	});

	// Downstream full-span reader automatically waits for ParallelFor Join
	(void)System.AddTask("Sum10k", [&](Maho::FTaskBuilder& B)
	{
		auto Span = B.ReadSpan(Values);
		auto Out  = B.Write(TotalSum);
		return [Span, Out]()
		{
			std::int64_t Acc = 0;
			for (int V : Span) { Acc += V; }
			*Out = Acc;
		};
	});

	// Downstream single-element reader ALSO automatically waits for ParallelFor Join (byte-interval overlap!)
	(void)System.AddTask("InspectElem5000", [&](Maho::FTaskBuilder& B)
	{
		auto Elem = B.Read(Values[5000]);
		auto Out  = B.Write(Element5000Read);
		return [Elem, Out]()
		{
			*Out = *Elem;
		};
	});

	System.Wait();
	Trace.SetEnabled(false);

	// Expected sum of 2*(1 + 2 + ... + 10000) = 10000 * 10001 = 100,010,000
	Expect(TotalSum == 100010000ll, "Chunked ParallelFor updated all 10,000 elements accurately");
	Expect(Element5000Read == 10002, "Single-element reader automatically waited for chunked ParallelFor");

#if MAHO_WITH_TRACE
	const std::string Json = Trace.ExportChromeTraceJson();
	const std::string Dot  = Trace.ExportGraphvizDot();
	Expect(Trace.RecordedEventCount() >= 40 && Trace.RecordedEdgeCount() >= 40
		&& Json.find("Double10k") != std::string::npos
		&& Dot.find("digraph MahoTaskGraph") != std::string::npos,
		"FTaskTrace captured spans & edges and exported valid Chrome JSON + Graphviz DOT");
#endif

	System.Shutdown();
}

// 5. Parallel Event Sink + TEventChannel data-driven communication
void TestParallelEventChannel()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::TParallelEventSink<int> Sink(Pool);
	Maho::TEventChannel<int>      Channel;
	int ConsumerASum = 0;
	int ConsumerBSum = 0;

	(void)System.Advance(1);

	for (int I = 1; I <= 16; ++I)
	{
		(void)System.AddTask("EmitEvent", [&Sink, I](Maho::FTaskBuilder& B)
		{
			auto SinkRead = B.Read(Sink);
			return [SinkRead, I]() { SinkRead->PushConcurrent(I); };
		});
	}

	(void)System.AddTask("DrainEvents", [&Sink, &Channel](Maho::FTaskBuilder& B)
	{
		auto S = B.Write(Sink);
		auto C = B.Write(Channel);
		return [S, C]() { S->DrainTo(*C); };
	});

	(void)System.AddTask("ConsumerA", [&Channel, &ConsumerASum](Maho::FTaskBuilder& B)
	{
		auto C   = B.Read(Channel);
		auto Out = B.Write(ConsumerASum);
		return [C, Out]()
		{
			for (int V : *C) { *Out += V; }
		};
	});
	(void)System.AddTask("ConsumerB", [&Channel, &ConsumerBSum](Maho::FTaskBuilder& B)
	{
		auto C   = B.Read(Channel);
		auto Out = B.Write(ConsumerBSum);
		return [C, Out]()
		{
			for (int V : *C) { *Out += V * 2; }
		};
	});

	System.Wait();
	Expect(Channel.Size() == 16 && ConsumerASum == 136 && ConsumerBSum == 272,
		"TParallelEventSink -> TEventChannel auto-scheduled 16 writers -> drain -> 2 parallel readers");

	// Cross-domain TMailbox<std::unique_ptr<int>>: background FThreadedServer -> main FTaskSystem
	Maho::FThreadedServer BgServer("BgWorker");
	Expect(BgServer.Initialize(), "Background FThreadedServer initialized for TMailbox test");
	Maho::TMailbox<std::unique_ptr<int>> Mailbox;
	for (int I = 1; I <= 8; ++I)
	{
		BgServer.Post([&Mailbox, I]() { Mailbox.Push(std::make_unique<int>(I * 10)); });
	}
	BgServer.Flush();

	Maho::TEventChannel<std::unique_ptr<int>> Delivered;
	int MailboxSum = 0;
	(void)System.Advance(2);
	(void)System.AddTask("DrainMailbox", [&Mailbox, &Delivered](Maho::FTaskBuilder& B)
	{
		auto Box = B.Write(Mailbox);
		auto Out = B.Write(Delivered);
		return [Box, Out]() { Box->DrainTo(*Out); };
	});
	(void)System.AddTask("ConsumeMailbox", [&Delivered, &MailboxSum](Maho::FTaskBuilder& B)
	{
		auto In  = B.Read(Delivered);
		auto Sum = B.Write(MailboxSum);
		return [In, Sum]()
		{
			for (const auto& Ptr : *In) { *Sum += *Ptr; }
		};
	});
	System.Wait();
	BgServer.Shutdown();
	Expect(Mailbox.Empty() && MailboxSum == 360,
		"TMailbox transferred move-only unique_ptr ownership from FThreadedServer into FTaskSystem");

	System.Shutdown();
}

// 6. Real anonymous DLL plugin: Shadow-Copy + InstallBatch + GetService + QuiescenceFence + Reload + Uninstall
void TestAnonymousPluginLifecycle()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true); // enables unlocked original DLL on Windows for hot-reload

	Expect(Maho::GetService<Maho::Sandbox::IScoringService>() == nullptr,
		"Before Install: IScoringService is absent");

	const std::array<std::string_view, 1> Batch{ "SandboxPlugin" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SandboxPlugin"),
		"FModuleManager::InstallBatch installed anonymous SandboxPlugin.dll with Shadow-Copy");

	auto* Scoring = Maho::GetService<Maho::Sandbox::IScoringService>();
	Expect(Scoring != nullptr, "Maho::GetService<IScoringService>() resolved across DLL boundary without RTTI");

	using FGetVersionFn = std::int32_t (*)();
	const auto GetVer = Modules.GetSymbolAs<FGetVersionFn>("SandboxPlugin", "SandboxPluginGetVersion");
	Expect(GetVer != nullptr && GetVer() == 2026,
		"FModuleManager::GetSymbolAs resolved extern \"C\" symbol from shadow-copied anonymous DLL");

	if (Scoring != nullptr)
	{
		(void)System.Advance(1);
		for (int I = 0; I < 10; ++I)
		{
			(void)System.AddTask("AddScoreTask", [Scoring](Maho::FTaskBuilder&)
			{
				return [Scoring]() { Scoring->AddScore(5); };
			});
		}

		// Reload() triggers QuiescenceFence (System.Wait()), Shutdown, DestroyModule, FreeLibrary (removing
		// the shadow file), then re-copies and re-installs cleanly!
		Expect(Modules.Reload("SandboxPlugin"),
			"FModuleManager::Reload fenced TaskSystem, unloaded shadow DLL, and reloaded cleanly");

		auto* Reloaded = Maho::GetService<Maho::Sandbox::IScoringService>();
		Expect(Reloaded != nullptr && Reloaded->GetTotalScore() == 0,
			"Reloaded plugin starts with clean fresh state");
	}

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetService<Maho::Sandbox::IScoringService>() == nullptr,
		"UninstallAll unloaded all anonymous plugins cleanly");
	System.Shutdown();
}

// 7. End-to-end MiniEngine: Mode 1 + Mode 2 + TEventChannel across 12 pipelined frames
void TestMiniEngineEndToEnd()
{
	Maho::Sandbox::FMiniHost Host;
	Expect(Host.Initialize(), "MiniHost initialized");

	for (std::size_t I = 0; I < Maho::Sandbox::FMiniWorld::KBodyCount; ++I)
	{
		Host.State().Bodies[I].Position = 0.0f;
		Host.State().Bodies[I].Velocity = static_cast<float>(I + 1);
	}

	constexpr std::uint64_t KTotalFrames = 12;
	for (std::uint64_t Frame = 1; Frame <= KTotalFrames; ++Frame)
	{
		Host.RunFrame(Frame, 0.5f, (Frame % 2) == 0);
	}
	Host.Shutdown();

	Expect(Host.Submitted() == KTotalFrames && Host.BufferSubmits() == KTotalFrames,
		"MiniEngine recorded once and submitted 12 frames");
	Expect(std::fabs(Host.State().Bodies[0].Position - 6.0f) < 1e-4f,
		"Body[0] advanced accurately across 12 pipelined frames");
	Expect(std::fabs(Host.State().Bodies[7].Position - 48.0f) < 1e-4f,
		"Body[7] advanced accurately in parallel");
	Expect(std::fabs(Host.State().LastReport - 6.0f) < 1e-4f,
		"Report observed exact final Tally slot value (6.0)");
	Expect(std::fabs(Host.State().AuditSum - 21.0f) < 1e-4f,
		"Mode 2 DynamicAudit interoperated cleanly with Mode 1 Report (21.0)");
	Expect(Host.State().AudioAlertCount == 9 && Host.State().HudAlertCount == 9
		&& Host.State().ThresholdEvents.Empty(),
		"TEventChannel delivered 9 events to both parallel consumers and cleared per frame");
}

// ── Step 3.0: DOTS ECS (Archetype + 16 KB chunk + Fluent Query + EntityCommandBuffer) ────────────

constexpr float     KWorldDt          = 0.05f;
constexpr int       KWorldFrameCount  = 20;
constexpr int       KWorldMeshCount   = 1000;
constexpr int       KWorldHiddenCount = 10;
constexpr float     KWorldPulseRate   = 4.0f;
constexpr float     KWorldLinearVX    = 0.5f;
constexpr float     KWorldLinearVY    = -0.25f;
constexpr float     KWorldLinearVZ    = 1.0f;
constexpr float     KWorldAngularVY   = 0.1f;
constexpr int       KDotsEntityCount  = 2000;
constexpr float     KDotsVelX         = 1.0f;
constexpr float     KDotsVelZ         = -0.25f;

// Step 4.3: the SECOND container's population. A different size and a wildly different velocity make
// "did the query touch the wrong container?" a numeric impossibility rather than a judgement call.
constexpr int   KDotsSecondWorldCount = 100;
constexpr float KDotsSecondVelX       = 100.0f;

// Step 4.3: the number of entities the world-switch test puts into the second project container.
constexpr int KWorldSecondWorldCount = 3;

[[nodiscard]] bool NearlyEqual(float Lhs, float Rhs, float Tolerance = 1e-4f)
{
	return std::fabs(Lhs - Rhs) <= Tolerance;
}

[[nodiscard]] bool NearlyEqual(const Maho::FVec3& Lhs, const Maho::FVec3& Rhs, float Tolerance = 1e-4f)
{
	return NearlyEqual(Lhs.X, Rhs.X, Tolerance)
		&& NearlyEqual(Lhs.Y, Rhs.Y, Tolerance)
		&& NearlyEqual(Lhs.Z, Rhs.Z, Tolerance);
}

[[nodiscard]] bool IsFiniteMatrix(const Maho::FMat4& Matrix)
{
	for (const float Value : Matrix.M)
	{
		if (!std::isfinite(Value))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] Maho::FVec3 ProjectToNdc(const Maho::FMat4& Projection, const Maho::FVec4& Point)
{
	const Maho::FVec4 Clip     = Projection * Point;
	const float       InverseW = 1.0f / Clip.W;
	return Maho::FVec3{ Clip.X * InverseW, Clip.Y * InverseW, Clip.Z * InverseW };
}

/// @brief Compile-time regression guard: neither camera struct may grow an `Aspect` field.
template <typename TCamera>
concept CHasAspectMember = requires(const TCamera& Camera) { Camera.Aspect; };

static_assert(!CHasAspectMember<Maho::FCameraComponent> && !CHasAspectMember<Maho::FRenderCamera>,
	"Aspect ratio belongs to the render target, never to the game-side camera");

// ── Step 3.0 external systems, re-pointed at the project world in Step 4.3 ───────────────────────

/// @brief Velocity integration through `World->Query().ScheduleParallel(...)` (read Vel, write Transform).
class FCustomMotionSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Sandbox.CustomMotion";
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float Delta = static_cast<float>(Dt);
		(void)World.Query().WithAll<Maho::FTransformComponent, Maho::FVelocityComponent>()
			.ScheduleParallel(Tasks, "Sandbox.CustomMotion",
				[Delta](Maho::FTransformComponent& Transform, const Maho::FVelocityComponent& Velocity)
				{
					Transform.Position += Velocity.LinearVelocity * Delta;
					Transform.RotationEuler += Velocity.AngularVelocity * Delta;
				});
	}
};

/// @brief Second writer of the SAME component: proves the ledger serializes writer/writer automatically.
class FCustomPulseSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Sandbox.CustomPulse";
	}

	[[nodiscard]] Maho::EGameWorldSystemPhase GetPhase() const noexcept override
	{
		return Maho::EGameWorldSystemPhase::Simulation;
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float PulseDelta = static_cast<float>(Dt) * KWorldPulseRate;
		(void)World.Query().WithAll<Maho::FTransformComponent>()
			.ScheduleParallel(Tasks, "Sandbox.CustomPulse",
				[PulseDelta](Maho::FTransformComponent& Transform)
				{
					Transform.Position.Y += PulseDelta;
				});
	}
};

// 8. IMath self-consistency + interface-layer anti-regression (zero third-party leakage)
void TestInterfaceMathAndStructure()
{
	// 8a. Identity
	const Maho::FVec4 Point{ 1.0f, 2.0f, 3.0f, 1.0f };
	const Maho::FVec4 IdentityApplied = Maho::FMat4::Identity() * Point;
	Expect(NearlyEqual(IdentityApplied.X, Point.X) && NearlyEqual(IdentityApplied.Y, Point.Y)
			&& NearlyEqual(IdentityApplied.Z, Point.Z) && NearlyEqual(IdentityApplied.W, Point.W),
		"IMath: FMat4::Identity() * V == V");

	// 8b. MakeTRS = T * Rz * Ry * Rx * S (right-handed Y rotation, uniform scale 2)
	const Maho::FMat4 Model = Maho::FMat4::MakeTRS(
		Maho::FVec3{ 10.0f, 0.0f, 0.0f },
		Maho::FVec3{ 0.0f, Maho::KPi * 0.5f, 0.0f },
		Maho::FVec3{ 2.0f, 2.0f, 2.0f });
	const Maho::FVec4 Modeled = Model * Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	Expect(NearlyEqual(Maho::FVec3{ Modeled.X, Modeled.Y, Modeled.Z },
			Maho::FVec3{ 10.0f, 0.0f, -2.0f }),
		"IMath: MakeTRS(Pos, {0, 90deg, 0}, {2,2,2}) maps (1,0,0,1) to (10,0,-2,1)");

	// 8c. Quaternion rotation matches the rotation matrix (and ToMat4 matches RotationY)
	const Maho::FQuat QuarterTurn = Maho::FQuat::FromAxisAngle(
		Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f);
	const Maho::FVec3 QuatRotated = QuarterTurn.RotateVector(Maho::FVec3{ 1.0f, 0.0f, 0.0f });
	const Maho::FVec4 MatRotated = Maho::FMat4::RotationY(Maho::KPi * 0.5f) * Maho::FVec4{ 1.0f, 0.0f, 0.0f, 0.0f };
	Expect(NearlyEqual(QuatRotated, MatRotated.XYZ())
			&& NearlyEqual(QuatRotated, Maho::FVec3{ 0.0f, 0.0f, -1.0f }),
		"IMath: FQuat::FromAxisAngle(+Y, 90deg).RotateVector(1,0,0) == FMat4::RotationY result");

	const Maho::FVec3 ArbitraryEuler{ 0.3f, -0.7f, 1.1f };
	const Maho::FMat4 EulerMatrix = Maho::FMat4::MakeTRS(
		Maho::FVec3{}, ArbitraryEuler, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
	const Maho::FMat4 QuatMatrix = Maho::FMat4::MakeTRS(
		Maho::FVec3{}, Maho::FQuat::FromEulerXYZ(ArbitraryEuler), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
	bool bEulerQuatAgree = true;
	for (std::size_t Index = 0; Index < 16; ++Index)
	{
		bEulerQuatAgree = bEulerQuatAgree && NearlyEqual(EulerMatrix.M[Index], QuatMatrix.M[Index]);
	}
	Expect(bEulerQuatAgree, "IMath: FromEulerXYZ quaternion reproduces the Euler MakeTRS matrix");

	// 8d. Vulkan perspective: [0, 1] depth + Y flip
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(
		60.0f * Maho::KDegToRad, 16.0f / 9.0f, 0.1f, 100.0f);
	const Maho::FVec3 NearNdc = ProjectToNdc(Projection, Maho::FVec4{ 0.0f, 0.0f, -0.1f, 1.0f });
	const Maho::FVec3 FarNdc  = ProjectToNdc(Projection, Maho::FVec4{ 0.0f, 0.0f, -100.0f, 1.0f });
	Expect(NearlyEqual(NearNdc.Z, 0.0f) && NearlyEqual(FarNdc.Z, 1.0f),
		"IMath: Perspective maps the near plane to NDC z=0 and the far plane to NDC z=1 (Vulkan [0,1])");
	Expect(Projection.At(1, 1) < 0.0f,
		"IMath: Perspective flips Y (M[1][1] < 0) to match Vulkan's Y-down NDC");

	// 8e. No aspect ratio on either camera struct (it belongs to the render target)
	Expect(!CHasAspectMember<Maho::FCameraComponent> && !CHasAspectMember<Maho::FRenderCamera>,
		"IMath/ISceneMirror: camera structs expose FovY/NearZ/FarZ only (aspect ratio is render-target side)");

	// 8f. Interface-layer anti-regression: copy region must default to the WHOLE mip, not one texel
	const Maho::FRHITextureCopyRegion DefaultCopyRegion{};
	Expect(DefaultCopyRegion.Extent.Width == 0 && DefaultCopyRegion.Extent.Height == 0
			&& DefaultCopyRegion.Extent.Depth == 0,
		"IRHI: FRHITextureCopyRegion::Extent defaults to {0,0,0} (whole mip), never {1,1,1}");

	const Maho::FRHIExtent3D DefaultExtent{};
	Expect(DefaultExtent.Width == 1 && DefaultExtent.Height == 1 && DefaultExtent.Depth == 1,
		"IRHI: FRHIExtent3D keeps its own {1,1,1} texture-desc default");

	const Maho::ERHITextureUsage TextureUsage =
		Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled;
	Expect(Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::ColorAttachment)
			&& Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::Sampled)
			&& !Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::TransferDst),
		"IRHI: texture usage bitmask supports operator| and HasFlag");

	Expect(sizeof(Maho::FRHIBufferHandle) == 8 && sizeof(Maho::FRHITextureHandle) == 8
			&& sizeof(Maho::FRHIPipelineHandle) == 8 && sizeof(Maho::FRHICommandListHandle) == 8
			&& sizeof(Maho::FEntity) == 8,
		"IRHI/ECS: every cross-DLL handle is an 8-byte {Index, Generation} value");

	const Maho::FMeshGeometry    EmptyMesh{};
	Expect(!EmptyMesh.IsValid() && Maho::FRDGTextureHandle{}.IsValid() == false,
		"IRender: default FMeshGeometry / FRDGTextureHandle are invalid (no half-bound mesh)");
}

// ── Step 4.3 (A): standalone `ECS.dll` -- a PURE multi-instance data container ─────────────────────
//
// No `GameWorld`, no `Components`, no `SceneMirror`, no `Platform`: the factory hands out two completely
// independent containers and everything below proves they share NOTHING -- entities, archetypes, chunks,
// write clocks, command buffers and parallel queries. The custom components declared at the top of this
// file are deliberately NOT the standard ones: `ECS.dll` never saw them at compile time.
void TestECSPluginStandalone()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetECSService() == nullptr && Maho::GetGameWorld() == nullptr
			&& Maho::GetSceneMirror() == nullptr,
		"ECS before Install: the ECS factory / GameWorld / SceneMirror are all absent");
	Expect(Pool.GetWorkerCount() > 1u,
		"ECS: the suite runs on a genuine multi-worker FWorkerPool");

	const std::array<std::string_view, 4> Batch{ "ECS", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("ECS"),
		"ECS: ECS.dll installed from an unordered batch (GameWorld / Components deliberately absent)");

	Maho::IECSService* ECS = Maho::GetECSService();
	Expect(ECS != nullptr && Maho::GetGameWorld() == nullptr && Maho::GetSceneMirror() == nullptr
			&& Maho::GetPlatform() == nullptr,
		"ECS: ECS.dll alone provides the container factory with zero world / mirror / platform dependency");
	if (ECS == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── TWO independent containers from ONE factory (the whole point of Step 4.3) ─────────────────
	Maho::IECSRegistry* RegistryA = ECS->CreateRegistry("WorldA");
	Maho::IECSRegistry* RegistryB = ECS->CreateRegistry("WorldB");
	Expect(RegistryA != nullptr && RegistryB != nullptr && RegistryA != RegistryB
			&& ECS->GetRegistryCount() == 2,
		"ECS: CreateRegistry handed out TWO distinct containers (GetRegistryCount == 2)");
	if (RegistryA == nullptr || RegistryB == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(RegistryA->GetName() == "WorldA" && RegistryB->GetName() == "WorldB",
		"ECS: every container carries its own diagnostics name");
	Expect(RegistryA->GetEntityCount() == 0u && RegistryB->GetEntityCount() == 0u
			&& RegistryA->GetArchetypeCount() == 0u && RegistryB->GetArchetypeCount() == 0u,
		"ECS: both containers start genuinely empty (no shared state)");

	// ── Component registry (per container, generic, TypeId-keyed) ────────────────────────────────
	Expect(RegistryA->RegisterComponent<FCustomPos>() && RegistryA->RegisterComponent<FCustomVel>()
			&& RegistryA->RegisterComponent<FCustomHealth>() && RegistryA->RegisterComponent<FEnemyTag>()
			&& RegistryA->RegisterComponent<FBossTag>() && RegistryA->RegisterComponent<FDisabledTag>(),
		"ECS: six arbitrary components (3 data + 3 zero-byte tags) registered on container A");
	Expect(RegistryB->RegisterComponent<FCustomPos>() && RegistryB->RegisterComponent<FCustomVel>(),
		"ECS: container B registers its OWN two components");
	Expect(RegistryA->GetRegisteredComponentCount() == 6u
			&& RegistryB->GetRegisteredComponentCount() == 2u,
		"ECS: the component ledgers are per container (A == 6, B == 2)");

	Expect(RegistryA->RegisterComponent<FCustomPos>(),
		"ECS: re-registering the same layout is idempotent (returns true)");
	{
		Maho::FComponentTypeDesc Conflicting = Maho::MakeComponentDesc<FCustomPos>();
		Conflicting.Size += 4u;
		Expect(!RegistryA->RegisterComponentRaw(Conflicting),
			"ECS: a conflicting Size for the same TypeId is rejected");
	}
	Expect(Maho::MakeComponentDesc<FEnemyTag>().Size == 0u
			&& Maho::MakeComponentDesc<FEnemyTag>().Alignment == 1u,
		"ECS: a zero-byte tag component reports Size == 0 (it owns no column bytes at all)");

	// ── Ledger token BEFORE registration (Step 3.1 regression) ───────────────────────────────────
	{
		Expect(RegistryA->GetComponentLedgerToken<FCustomTokenFirst>() != nullptr,
			"ECS: GetComponentLedgerToken<T>() mints a token for a component that is not registered yet");
		Expect(RegistryA->RegisterComponent<FCustomTokenFirst>(),
			"ECS: RegisterComponent<T>() after an on-demand token succeeds (placeholder layout filled in)");
		Expect(RegistryA->RegisterComponent<FCustomTokenFirst>(),
			"ECS: the registered component is still idempotent for its real layout");

		Maho::FComponentTypeDesc Conflicting = Maho::MakeComponentDesc<FCustomTokenFirst>();
		Conflicting.Size += 8u;
		Expect(!RegistryA->RegisterComponentRaw(Conflicting),
			"ECS: after the real layout landed, a conflicting size is rejected again");
	}

	// ── One-write archetype creation across several 16 KB chunks (container A) ───────────────────
	std::vector<Maho::FEntity> Entities;
	Entities.reserve(KDotsEntityCount);
	std::size_t CreatedCount = 0;
	for (int Index = 0; Index < KDotsEntityCount; ++Index)
	{
		FCustomPos Position;
		Position.X = static_cast<float>(Index);
		Position.Y = static_cast<float>(Index); // doubles as the entity's own id (Vel.Y == 0)
		Position.Z = 0.5f;

		FCustomVel Velocity;
		Velocity.X = KDotsVelX;
		Velocity.Z = KDotsVelZ;

		const Maho::FEntity Entity = RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth,
			FEnemyTag>(Position, Velocity, FCustomHealth{ 10.0f }, FEnemyTag{});
		if (Entity.IsValid())
		{
			++CreatedCount;
			Entities.push_back(Entity);
		}
	}
	Expect(CreatedCount == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: CreateEntity<Pos,Vel,Health,EnemyTag> created 2000 entities in ONE archetype write each");
	Expect(RegistryA->GetEntityCount() == static_cast<std::size_t>(KDotsEntityCount)
			&& Entities.size() == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: container A reports 2000 live entities");
	Expect(RegistryA->GetArchetypeCount() == 1u,
		"ECS: one identical signature produces exactly one archetype");
	Expect(RegistryA->GetChunkCount() >= 2u,
		"ECS: 2000 entities are spread over several 16 KB chunks (SoA column locality)");

	// ── Container B: its own entities, its own archetype/chunk table ────────────────────────────
	std::vector<Maho::FEntity> EntitiesB;
	EntitiesB.reserve(KDotsSecondWorldCount);
	for (int Index = 0; Index < KDotsSecondWorldCount; ++Index)
	{
		FCustomPos Position;
		// B's own coordinate frame: `Y` is the row id, `X` carries a +1000 offset no container-A entity
		// ever has. A query that accidentally walked A's chunks could not satisfy the invariant below.
		Position.X = 1000.0f + static_cast<float>(Index);
		Position.Y = static_cast<float>(Index);
		FCustomVel Velocity;
		Velocity.X = KDotsSecondVelX;
		(void)RegistryB->CreateEntity<FCustomPos, FCustomVel>(Position, Velocity);
	}
	Expect(RegistryB->GetEntityCount() == static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: container B holds exactly its own 100 entities");
	Expect(RegistryA->GetEntityCount() == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: creating entities in B did NOT touch A (GetEntityCount stayed 2000)");
	Expect(RegistryB->GetArchetypeCount() == 1u && RegistryB->GetChunkCount() == 1u,
		"ECS: B owns one archetype / one chunk, independent of A's chunk table");
	Expect(RegistryB->GetRegisteredComponentCount() == 2u
			&& RegistryA->GetRegisteredComponentCount() == 7u,
		"ECS: B never saw the components registered on A (A==7 after the token regression)");

	Expect(RegistryA->Query().WithAll<FCustomPos, FCustomVel>().Count()
			== static_cast<std::size_t>(KDotsEntityCount)
		&& RegistryB->Query().WithAll<FCustomPos, FCustomVel>().Count()
			== static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: the same query answers each container with ITS OWN row count");
	Expect(RegistryB->Query().WithAll<FCustomHealth>().Count() == 0u
		&& RegistryB->Query().WithAll<FEnemyTag>().Count() == 0u,
		"ECS: A's archetypes are invisible to B (0 matches for A-only components)");

	// ── Independent write clocks (`BeginFrame` is a per-container data clock) ────────────────────
	RegistryA->BeginFrame(7);
	Expect(RegistryA->GetCurrentFrame() == 7u && RegistryA->GetWriteVersion() == 7u,
		"ECS: BeginFrame advances A's frame + write clock");
	Expect(RegistryB->GetCurrentFrame() == 0u && RegistryB->GetWriteVersion() == 1u,
		"ECS: B's clock is untouched by A's BeginFrame (fully independent)");

	// ── Parallel queries over BOTH containers through the SAME host task system ─────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(1);
		RegistryA->BeginFrame(Adv.Frame);
		RegistryB->BeginFrame(Adv.Frame);

		const Maho::FTaskHandle HandleA = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.MoveA",
				[](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X;
				});
		const Maho::FTaskHandle HandleB = RegistryB->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.MoveB",
				[](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X;
				});
		Expect(HandleA.IsValid() && HandleB.IsValid(),
			"ECS: two containers scheduled their chunk tasks into one flat FTaskSystem");
		System.Wait();

		bool bAOnly = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bAOnly](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				if (!NearlyEqual(Position.X, Position.Y + Velocity.X))
				{
					bAOnly = false;
				}
			});
		bool bBOnly = true;
		RegistryB->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bBOnly](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				// B's invariant: `X == Y + 1000 + Vel.X` and `Y` is still one of B's own row ids.
				if (!NearlyEqual(Position.X, Position.Y + 1000.0f + Velocity.X)
					|| Position.Y < 0.0f
					|| Position.Y >= static_cast<float>(KDotsSecondWorldCount))
				{
					bBOnly = false;
				}
			});
		Expect(bAOnly, "ECS: A's parallel query integrated A's 2000 rows exactly (+Vel.X each)");
		Expect(bBOnly, "ECS: B's parallel query integrated B's 100 rows exactly (+100 each, own data)");
	}

	// ── Fluent-query parallel integration over 20 frames (container A) ───────────────────────────
	const float Step = KWorldDt;
	for (int Frame = 2; Frame <= KWorldFrameCount + 1; ++Frame)
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(Frame));
		RegistryA->BeginFrame(Adv.Frame);
		(void)RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.Integrate",
				[Step](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X * Step;
					Position.Y += Velocity.Y * Step;
					Position.Z += Velocity.Z * Step;
				});
	}
	System.Wait();

	std::size_t IntegratedCount   = 0;
	bool        bIntegrationExact = true;
	RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
		[&](const FCustomPos& Position, const FCustomVel& Velocity)
		{
			(void)Velocity;
			++IntegratedCount;
			const float ExpectedX = Position.Y + KDotsVelX + KDotsVelX * KWorldDt
				* static_cast<float>(KWorldFrameCount);
			const float ExpectedZ = 0.5f + KDotsVelZ * KWorldDt * static_cast<float>(KWorldFrameCount);
			if (!NearlyEqual(Position.X, ExpectedX, 1e-3f) || !NearlyEqual(Position.Z, ExpectedZ, 1e-3f))
			{
				bIntegrationExact = false;
			}
		});
	Expect(IntegratedCount == static_cast<std::size_t>(KDotsEntityCount) && bIntegrationExact,
		"ECS: 2000 entities integrated through ScheduleParallel across chunks (analytic error < 1e-3)");

	// ── ScheduleChunk: raw SoA column spans, one task per chunk ──────────────────────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(KWorldFrameCount) + 2u);
		RegistryA->BeginFrame(Adv.Frame);

		std::atomic<int> ChunksVisited{ 0 };
		const Maho::FTaskHandle Handle = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleChunk<Maho::TWrite<FCustomPos>, Maho::TRead<FCustomVel>>(System, "ECS.RawChunk",
				[&ChunksVisited](Maho::FEntityChunkView Chunk, Maho::TWriteSpan<FCustomPos> Position,
					Maho::TReadSpan<FCustomVel> Velocity)
				{
					if (Chunk.Entities != nullptr && Chunk.Count() > 0)
					{
						ChunksVisited.fetch_add(1, std::memory_order_relaxed);
					}
					for (std::size_t Row = 0; Row < Chunk.Count(); ++Row)
					{
						Position[Row].Z = Velocity[Row].Z * 2.0f;
					}
				});
		Expect(Handle.IsValid(), "ECS: ScheduleChunk<...> submitted one task per matching 16 KB chunk");
		System.Wait(Handle);
		Expect(ChunksVisited.load() == static_cast<int>(RegistryA->GetChunkCount()),
			"ECS: ScheduleChunk visited every 16 KB chunk exactly once");

		bool bRawColumnsExact = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bRawColumnsExact](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				if (!NearlyEqual(Position.Z, Velocity.Z * 2.0f))
				{
					bRawColumnsExact = false;
				}
			});
		Expect(bRawColumnsExact, "ECS: the raw SoA write reached every row of every chunk");
	}

	// ── Automatic parallel / serial derivation from the lambda signature ─────────────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(KWorldFrameCount) + 3u);
		RegistryA->BeginFrame(Adv.Frame);

		std::atomic<double> Sum{ 0.0 };

		// A: WRITE Pos.  B: WRITE Health, READ Pos + Vel (so it must follow A).  C: READ both.
		const Maho::FTaskHandle HandleA = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.DepA",
				[](FCustomPos& Position)
				{
					Position.X += 1.0f;
				});
		const Maho::FTaskHandle HandleB = RegistryA->Query()
			.WithAll<FCustomHealth, FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.DepB",
				[](FCustomHealth& Health, const FCustomPos& Position, const FCustomVel& Velocity)
				{
					Health.Hp = (Position.X * 2.0f) + Velocity.Z;
				});
		const Maho::FTaskHandle HandleC = RegistryA->Query().WithAll<FCustomPos, FCustomHealth>()
			.ScheduleParallel(System, "ECS.DepC",
				[&Sum](const FCustomPos& Position, const FCustomHealth& Health)
				{
					Sum.fetch_add(static_cast<double>(Position.X + Health.Hp), std::memory_order_relaxed);
				});
		Expect(HandleA.IsValid() && HandleB.IsValid() && HandleC.IsValid(),
			"ECS: three same-frame queries scheduled (write/write/read on overlapping components)");
		System.Wait();

		// X_i is i + 2 after the +1 pass and the 20-frame integration; +1 in this frame => i + 3;
		// Hp = 2*(i+3) + (-0.25), so X + Hp sums to 3*i + 8.75.
		double ExpectedSum = 0.0;
		for (int Index = 0; Index < KDotsEntityCount; ++Index)
		{
			ExpectedSum += 3.0 * (static_cast<double>(Index) + 3.0) + static_cast<double>(KDotsVelZ);
		}
		Expect(std::fabs(Sum.load() - ExpectedSum) <= 1e-3 * ExpectedSum,
			"ECS: the ledger serialized Writer->Reader->Reader automatically (100% deterministic sum)");
	}

	// ── Fluent filters: WithAll / WithNone / WithAny / ForEach ───────────────────────────────────
	bool bTagged = true;
	for (int Index = 0; Index < 5; ++Index)
	{
		bTagged = RegistryA->AddTag<FDisabledTag>(Entities[100 + Index]) && bTagged;
	}
	for (int Index = 0; Index < 7; ++Index)
	{
		bTagged = RegistryA->AddTag<FBossTag>(Entities[200 + Index]) && bTagged;
	}
	Expect(bTagged, "ECS: AddTag<Disabled>/<Boss> triggered two archetype migrations (12 entities)");
	Expect(RegistryA->GetArchetypeCount() == 3u,
		"ECS: base / base+Disabled / base+Boss == three archetypes (no duplicate signature)");

	Expect(RegistryA->Query().WithAll<FEnemyTag>().WithNone<FDisabledTag>().Count()
			== static_cast<std::size_t>(KDotsEntityCount) - 5u,
		"ECS: .WithAll<Enemy>.WithNone<Disabled> filters to exactly 1995 entities");
	Expect(RegistryA->Query().WithAny<FBossTag, FDisabledTag>().Count() == 12u,
		"ECS: .WithAny<Boss, Disabled> matches exactly the 12 tagged entities");
	Expect(RegistryA->Query().WithAll<FCustomPos>().WithNone<FEnemyTag>().Count() == 0u,
		"ECS: .WithNone<Enemy> excludes every archetype (0 matches)");
	Expect(RegistryA->Query().WithAll<FCustomPos>().ChunkCount() >= 2u,
		"ECS: .ChunkCount() reports the chunk granularity of the match");

	std::size_t Iterated = 0;
	RegistryA->Query().WithAll<FEnemyTag>().WithNone<FDisabledTag>().ForEach(
		[&Iterated](const Maho::FEntity Entity, const FCustomPos& Position)
		{
			(void)Position;
			if (Entity.IsValid())
			{
				++Iterated;
			}
		});
	Expect(Iterated == static_cast<std::size_t>(KDotsEntityCount) - 5u,
		"ECS: .ForEach visits exactly the filtered entities on the calling thread");

	// ── Real archetype migration preserves the surviving columns ─────────────────────────────────
	{
		const Maho::FEntity Migrating = Entities[0];
		const FCustomPos    PosBefore = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomPos>(Migrating);
		const FCustomVel    VelBefore = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomVel>(Migrating);

		Expect(RegistryA->HasComponent<FCustomHealth>(Migrating),
			"ECS: the entity owns FCustomHealth before the migration");
		Expect(RegistryA->RemoveComponent<FCustomHealth>(Migrating),
			"ECS: RemoveComponent<Health> triggered a real archetype migration");
		Expect(!RegistryA->HasComponent<FCustomHealth>(Migrating),
			"ECS: the component is gone after the removal migration");
		Expect(RegistryA->GetArchetypeCount() == 4u,
			"ECS: the removal created a fourth archetype (Pos+Vel+Enemy)");

		const FCustomPos PosAfterRemove = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomPos>(Migrating);
		const FCustomVel VelAfterRemove = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomVel>(Migrating);
		Expect(PosAfterRemove.X == PosBefore.X && PosAfterRemove.Y == PosBefore.Y
				&& PosAfterRemove.Z == PosBefore.Z && VelAfterRemove.X == VelBefore.X
				&& VelAfterRemove.Z == VelBefore.Z,
			"ECS: every surviving column survived the migration byte-for-byte");

		Expect(RegistryA->AddComponent<FCustomHealth>(Migrating, FCustomHealth{ 42.0f }),
			"ECS: AddComponent<Health> migrated the entity back");
		Expect(RegistryA->GetArchetypeCount() == 4u,
			"ECS: the cached migration edge reused the existing archetype (still four)");
		Expect(NearlyEqual(
				static_cast<const Maho::IECSRegistry*>(RegistryA)->GetComponent<FCustomHealth>(Migrating)->Hp,
				42.0f),
			"ECS: the newly added component carries the value that was passed in");
	}

	// ── WithChanged<T>: per-chunk LastWriteFrame filtering ───────────────────────────────────────
	std::uint64_t FrameCursor = static_cast<std::uint64_t>(KWorldFrameCount) + 4u;
	const auto AdvanceFrame = [&]()
	{
		const Maho::FFrameAdvance Adv = System.Advance(FrameCursor++);
		RegistryA->BeginFrame(Adv.Frame);
	};
	{
		AdvanceFrame();
		(void)RegistryA->Query().WithAll<FCustomPos>().ScheduleParallel(System, "ECS.TouchAll",
			[](FCustomPos& Position)
			{
				Position.Y += 0.0f;
			});
		System.Wait();

		const std::uint64_t Version1 = RegistryA->GetWriteVersion();
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(0u).Count()
				== static_cast<std::size_t>(KDotsEntityCount),
			"ECS: .WithChanged<Pos>(0) matches every entity right after a full write");

		AdvanceFrame();
		Expect(RegistryA->GetWriteVersion() > Version1,
			"ECS: GetWriteVersion advances with every BeginFrame");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1).Count() == 0u,
			"ECS: an untouched frame matches 0 entities (every chunk is skipped wholesale)");

		AdvanceFrame();
		(void)RegistryA->GetComponent<FCustomPos>(Entities[7]);

		std::vector<Maho::FEntityChunkView> ChangedChunks;
		RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1)
			.CollectChunks(ChangedChunks);
		std::size_t ChangedEntities = 0;
		bool        bTargetInChunk  = false;
		for (const Maho::FEntityChunkView& Chunk : ChangedChunks)
		{
			ChangedEntities += Chunk.EntityCount;
			for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				if (Chunk.Entities[Row] == Entities[7])
				{
					bTargetInChunk = true;
				}
			}
		}
		Expect(ChangedChunks.size() == 1u && bTargetInChunk,
			"ECS: touching ONE entity matches exactly the ONE 16 KB chunk that owns it");
		Expect(ChangedEntities > 0u && ChangedEntities < static_cast<std::size_t>(KDotsEntityCount),
			"ECS: the other chunks stayed invisible to .WithChanged<T>");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1).Count()
				== ChangedEntities,
			"ECS: .Count() agrees with the collected chunk row count");
	}

	// ── Per-worker EntityCommandBuffer + deterministic Playback (container A only) ──────────────
	{
		std::size_t ExpectedBoss     = 0;
		std::size_t ExpectedHealth   = 0;
		std::size_t ExpectedStripVel = 0;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				++ExpectedBoss;
				if (Velocity.X > 0.5f)
				{
					++ExpectedHealth;
				}
				if (Position.Y < 100.0f)
				{
					++ExpectedStripVel;
				}
			});
		Expect(ExpectedBoss == static_cast<std::size_t>(KDotsEntityCount)
				&& ExpectedHealth == static_cast<std::size_t>(KDotsEntityCount),
			"ECS: the ECB expectation counters are deterministic before recording");

		const std::size_t   EntitiesBefore = RegistryA->GetEntityCount();
		const std::size_t   EntitiesBBefore = RegistryB->GetEntityCount();
		Maho::FEntityCommandBuffer Ecb(Pool.GetParallelSlotCount());

		const Maho::FTaskHandle RecordHandle = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.EcbRecord",
				[&Ecb, &Pool](const Maho::FEntity Entity, const FCustomPos& Position,
					const FCustomVel& Velocity)
				{
					Maho::FEntityCommandBuffer::FParallelWriter Writer = Ecb.AsParallelWriter(Pool);
					Writer.AddTag<FBossTag>(Entity);
					if (Velocity.X > 0.5f)
					{
						Writer.AddComponent<FCustomHealth>(Entity, FCustomHealth{ 3.0f });
					}
					if (Position.Y < 100.0f)
					{
						Writer.RemoveComponent<FCustomVel>(Entity);
					}
				});
		Expect(RecordHandle.IsValid(), "ECS: the ECB recording query submitted its chunk tasks");
		System.Wait(RecordHandle);
		Expect(!Ecb.Empty() && Ecb.CommandCount() >= ExpectedBoss,
			"ECS: parallel workers recorded into their own lock-free buckets");

		{
			Maho::FEntityCommandBuffer::FParallelWriter Writer =
				Ecb.AsParallelWriter(static_cast<std::size_t>(0));
			for (int Index = 0; Index < 3; ++Index)
			{
				FCustomPos Spawn;
				Spawn.X = 12345.0f + static_cast<float>(Index);
				Spawn.Y = 99999.0f; // sentinel above every entity id (0..1999)
				Writer.CreateEntity<FCustomPos, FCustomVel, FEnemyTag>(Spawn, FCustomVel{}, FEnemyTag{});
			}
		}

		RegistryA->Playback(Ecb);
		Expect(Ecb.Empty() && Ecb.CommandCount() == 0,
			"ECS: Playback drained every bucket and cleared the buffer");
		Expect(RegistryA->GetEntityCount() == EntitiesBefore + 3u,
			"ECS: Playback created exactly the three recorded entities");
		Expect(RegistryB->GetEntityCount() == EntitiesBBefore,
			"ECS: A's ECB playback did not create a single entity in B (containers are isolated)");

		Expect(RegistryA->Query().WithAll<FBossTag>().Count() == ExpectedBoss,
			"ECS: every recorded AddTag<Boss> landed on its entity");
		Expect(RegistryA->Query().WithAll<FCustomHealth>().Count() == ExpectedHealth,
			"ECS: every recorded AddComponent<Health> landed on its entity");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithNone<FCustomVel>().Count()
				== ExpectedStripVel,
			"ECS: every recorded RemoveComponent<Vel> landed on its entity");

		std::size_t SpawnCount  = 0;
		bool        bSpawnExact = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel, FEnemyTag>().ForEach(
			[&](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				(void)Velocity;
				if (!NearlyEqual(Position.Y, 99999.0f))
				{
					return;
				}
				++SpawnCount;
				if (Position.X < 12345.0f || Position.X > 12347.0f)
				{
					bSpawnExact = false;
				}
			});
		Expect(SpawnCount == 3u && bSpawnExact,
			"ECS: ECB CreateEntity<...> wrote the exact initial data in a single archetype write");
	}

	// ── DestroyEntity: swap-and-pop + row table integrity + generation reuse ─────────────────────
	{
		struct FRowProbe
		{
			Maho::FEntity Entity;
			float         Y = 0.0f;
		};

		std::vector<FRowProbe> Probes;
		RegistryA->Query().WithAll<FCustomPos>().ForEach(
			[&Probes](const Maho::FEntity Entity, const FCustomPos& Position)
			{
				Probes.push_back(FRowProbe{ Entity, Position.Y });
			});

		const Maho::FEntity Victim = Entities[3];
		Expect(RegistryA->DestroyEntity(Victim) && !RegistryA->IsAlive(Victim),
			"ECS: DestroyEntity swap-and-popped the row and invalidated the handle");
		Expect(RegistryA->GetComponent<FCustomPos>(Victim) == nullptr
				&& !RegistryA->HasComponent<FCustomPos>(Victim),
			"ECS: a stale handle resolves to no component");

		std::size_t Mismatches = 0;
		for (const FRowProbe& Probe : Probes)
		{
			const Maho::FEntity Entity = Probe.Entity;
			if (Entity == Victim)
			{
				continue;
			}
			if (!RegistryA->IsAlive(Entity))
			{
				++Mismatches;
				continue;
			}
			const FCustomPos* Position = static_cast<const Maho::IECSRegistry*>(RegistryA)
				->GetComponent<FCustomPos>(Entity);
			if (Position == nullptr || Position->Y != Probe.Y)
			{
				++Mismatches;
			}
		}
		Expect(Mismatches == 0u,
			"ECS: every surviving entity still resolves to its OWN row after the swap-and-pop");

		const Maho::FEntity Recycled = RegistryA->CreateEntity();
		Expect(Recycled.Index == Victim.Index && Recycled.Generation > Victim.Generation
				&& !RegistryA->IsAlive(Victim),
			"ECS: the recycled slot bumps the generation, so the stale handle stays dead");
		Expect(RegistryA->DestroyEntity(Recycled), "ECS: the recycled handle destroys cleanly");
	}

	// ── A zero-byte tag must not consume a single column byte ───────────────────────────────────
	{
		constexpr int KCapacityProbe = 400;
		RegistryA->Clear();
		Expect(RegistryA->GetEntityCount() == 0u, "ECS: Clear drops every entity");
		for (int Index = 0; Index < KCapacityProbe; ++Index)
		{
			(void)RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth>(
				FCustomPos{}, FCustomVel{}, FCustomHealth{});
		}
		const std::size_t ChunksWithoutTag = RegistryA->GetChunkCount();
		RegistryA->Clear();
		for (int Index = 0; Index < KCapacityProbe; ++Index)
		{
			(void)RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth, FEnemyTag>(
				FCustomPos{}, FCustomVel{}, FCustomHealth{}, FEnemyTag{});
		}
		Expect(RegistryA->GetChunkCount() == ChunksWithoutTag && ChunksWithoutTag > 0u,
			"ECS: adding a zero-byte tag leaves the chunk count unchanged (no column bytes)");
		RegistryA->Clear();
	}

	// ── DestroyRegistry: the factory owns the lifetime, and only of ITS OWN containers ───────────
	Expect(RegistryB->GetEntityCount() == static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: B survived all of A's mutations, migrations and clears");
	Expect(!ECS->DestroyRegistry(nullptr), "ECS: DestroyRegistry(nullptr) is rejected");
	Expect(ECS->DestroyRegistry(RegistryB) && ECS->GetRegistryCount() == 1u,
		"ECS: DestroyRegistry freed container B (GetRegistryCount -> 1)");
	Expect(ECS->DestroyRegistry(RegistryB) == false,
		"ECS: a second DestroyRegistry of the same pointer is rejected (no double free)");
	Expect(RegistryA->GetEntityCount() == 0u && ECS->GetRegistryCount() == 1u,
		"ECS: destroying B left container A untouched and alive");
	Expect(ECS->DestroyRegistry(RegistryA) && ECS->GetRegistryCount() == 0u,
		"ECS: the factory is back to zero live containers after both were destroyed");

	Modules.UninstallAll();
	Expect(Maho::GetECSService() == nullptr && Modules.InstalledCount() == 0,
		"ECS: UninstallAll unloaded ECS.dll and dropped the factory");
	System.Shutdown();
}

// ── Step 4.3 (B): `GameWorld` + `SceneMirror` end-to-end, including a world switch ───────────────
//
// The project world owns the default container, the phase order and prefab instantiation; the mirror
// publishes whatever container is ACTIVE. The test therefore proves three distinct things:
//   1. two project phases order the systems (a publisher registered FIRST still sees this frame's writes);
//   2. `SetActiveRegistry` re-points the mirror to another container and back, with zero extra wiring;
//   3. `SpawnPrefab` composes a node hierarchy into world transforms in a pure CLI process (no Vulkan,
//      no RenderKit: the entities are still created, they simply carry no GPU mesh).
void TestGameWorldAndSceneMirror()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	// Deliberately unordered: SceneMirror is declared FIRST although it depends on GameWorld (which in
	// turn depends on ECS / Asset / StandardAssets -> Log / Paths / Name).
	const std::array<std::string_view, 9> Batch{ "SceneMirror", "GameWorld", "StandardAssets", "Asset",
		"ECS", "Log", "Config", "Paths", "Name" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SceneMirror")
			&& Modules.IsInstalled("GameWorld") && Modules.IsInstalled("ECS"),
		"GameWorld: the unordered batch installed SceneMirror.dll + GameWorld.dll + ECS.dll");

	Maho::IGameWorld*   World  = Maho::GetGameWorld();
	Maho::ISceneMirror* Mirror = Maho::GetSceneMirror();
	Maho::IECSService*  ECS    = Maho::GetECSService();
	Expect(World != nullptr && Mirror != nullptr && ECS != nullptr,
		"GameWorld: IGameWorld + ISceneMirror + IECSService are all live");
	Expect(Maho::GetPlatform() == nullptr,
		"GameWorld: no Platform involved (CLI / headless / server compatible)");
	if (World == nullptr || Mirror == nullptr || ECS == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IECSRegistry* DefaultRegistry = World->GetDefaultRegistry();
	Expect(DefaultRegistry != nullptr && World->GetRegistry() == DefaultRegistry,
		"GameWorld: the module created 'DefaultGameWorld' and made it the active container");
	Expect(ECS->GetRegistryCount() == 1u, "GameWorld: exactly one container exists at startup");
	Expect(World->GetSystemCount() == 1u,
		"GameWorld: the SceneMirror plugin registered exactly ONE publish system");

	// ── Scene: 1 camera + 1000 meshes (the first 10 invisible) through the world forwards ───────
	Maho::FTransformComponent CameraTransform;
	CameraTransform.Position = Maho::FVec3{ 0.0f, 0.0f, 5.0f };
	Maho::FCameraComponent CameraComponent;
	CameraComponent.Target   = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	CameraComponent.bPrimary = true;

	const Maho::FEntity CameraEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FCameraComponent>(CameraTransform, CameraComponent);
	Expect(CameraEntity.IsValid()
			&& World->HasComponent<Maho::FTransformComponent>(CameraEntity)
			&& World->HasComponent<Maho::FCameraComponent>(CameraEntity),
		"GameWorld: the camera entity was created in ONE archetype write through the forward");

	std::vector<Maho::FEntity> MeshEntities;
	MeshEntities.reserve(KWorldMeshCount);
	bool bMeshCreated = true;
	for (int Index = 0; Index < KWorldMeshCount; ++Index)
	{
		Maho::FTransformComponent Transform;
		Maho::FVelocityComponent  Velocity;
		Velocity.LinearVelocity  = Maho::FVec3{ KWorldLinearVX, KWorldLinearVY, KWorldLinearVZ };
		Velocity.AngularVelocity = Maho::FVec3{ 0.0f, KWorldAngularVY, 0.0f };

		Maho::FMeshRenderComponent Mesh;
		Mesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Cube);
		Mesh.BaseColor = Maho::FVec4{ 1.0f, 0.5f, 0.25f, 1.0f };
		Mesh.bVisible  = (Index >= KWorldHiddenCount);

		const Maho::FEntity Entity = World->CreateEntity<Maho::FTransformComponent,
			Maho::FVelocityComponent, Maho::FMeshRenderComponent>(Transform, Velocity, Mesh);
		bMeshCreated = bMeshCreated && Entity.IsValid();
		MeshEntities.push_back(Entity);
	}
	Expect(bMeshCreated && World->GetEntityCount() == static_cast<std::size_t>(KWorldMeshCount) + 1u,
		"GameWorld: 1 camera + 1000 mesh entities created in two archetypes");
	Expect(World->GetArchetypeCount() == 2u,
		"GameWorld: camera and mesh entities live in exactly two archetypes");

	// ── External systems (Simulation phase) + the plugin's PostSimulation publisher ─────────────
	FCustomMotionSystem MotionSystem;
	FCustomPulseSystem  PulseSystem;
	Expect(World->RegisterSystem(&MotionSystem) && World->RegisterSystem(&PulseSystem)
			&& World->GetSystemCount() == 3u,
		"GameWorld: three systems registered (publish + motion + pulse)");
	Expect(!World->RegisterSystem(&PulseSystem) && World->GetSystemCount() == 3u,
		"GameWorld: duplicate registration is rejected");

	for (std::uint64_t Frame = 1; Frame <= static_cast<std::uint64_t>(KWorldFrameCount); ++Frame)
	{
		const Maho::FFrameAdvance Adv = System.Advance(Frame);
		World->BuildFrame(System, Adv, static_cast<double>(KWorldDt));
	}
	System.Wait();

	// ── Analytic verification of the integrated transforms ──────────────────────────────────────
	const float TotalDt   = KWorldDt * static_cast<float>(KWorldFrameCount);
	const float ExpectedX = KWorldLinearVX * TotalDt;
	const float ExpectedY = (KWorldLinearVY * TotalDt) + (KWorldPulseRate * TotalDt);
	const float ExpectedZ = KWorldLinearVZ * TotalDt;
	const float ExpectedRotationY = KWorldAngularVY * TotalDt;

	bool bTransformsExact = true;
	for (const Maho::FEntity Entity : MeshEntities)
	{
		const Maho::FTransformComponent* Transform = static_cast<const Maho::IGameWorld*>(World)
			->GetComponent<Maho::FTransformComponent>(Entity);
		if (Transform == nullptr
			|| !NearlyEqual(Transform->Position, Maho::FVec3{ ExpectedX, ExpectedY, ExpectedZ }, 1e-3f)
			|| !NearlyEqual(Transform->RotationEuler.Y, ExpectedRotationY, 1e-3f))
		{
			bTransformsExact = false;
			break;
		}
	}
	Expect(bTransformsExact,
		"GameWorld: 1000 entities integrated exactly through ScheduleParallel over 20 frames");

	// ── Immutable snapshot publication (same frame, no one-frame lag) ───────────────────────────
	std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
	Expect(Snapshot != nullptr, "GameWorld: ISceneMirror published an immutable snapshot");
	Expect(Snapshot != nullptr
			&& Snapshot->FrameNumber == static_cast<std::uint64_t>(KWorldFrameCount),
		"GameWorld: Snapshot::FrameNumber equals the last advanced frame");
	Expect(Snapshot != nullptr
			&& Snapshot->Primitives.size() == static_cast<std::size_t>(KWorldMeshCount - KWorldHiddenCount),
		"GameWorld: the snapshot holds exactly the 990 VISIBLE primitives");

	if (Snapshot != nullptr)
	{
		std::vector<const Maho::FRenderPrimitive*> ByEntityIndex(
			static_cast<std::size_t>(KWorldMeshCount) + 8u, nullptr);
		bool bAllIndicesResolved = true;
		for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
		{
			if (Primitive.EntityIndex >= ByEntityIndex.size())
			{
				bAllIndicesResolved = false;
				continue;
			}
			ByEntityIndex[Primitive.EntityIndex] = &Primitive;
		}

		std::size_t VisibleChecked = 0;
		bool        bMatricesMatch = true;
		for (int Index = 0; Index < KWorldMeshCount; ++Index)
		{
			const Maho::FEntity Entity = MeshEntities[static_cast<std::size_t>(Index)];
			const Maho::FTransformComponent* Transform = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Entity);
			if (Transform == nullptr || Entity.Index >= ByEntityIndex.size())
			{
				bMatricesMatch = false;
				break;
			}

			const Maho::FRenderPrimitive* Primitive = ByEntityIndex[Entity.Index];
			const bool                    bVisible  = (Index >= KWorldHiddenCount);
			if (!bVisible)
			{
				if (Primitive != nullptr)
				{
					bMatricesMatch = false;
				}
				continue;
			}
			if (Primitive == nullptr)
			{
				bMatricesMatch = false;
				continue;
			}
			++VisibleChecked;
			if (Primitive->ObjectMatrix.M[12] != Transform->Position.X
				|| Primitive->ObjectMatrix.M[13] != Transform->Position.Y
				|| Primitive->ObjectMatrix.M[14] != Transform->Position.Z)
			{
				bMatricesMatch = false;
			}
		}
		Expect(bAllIndicesResolved && bMatricesMatch && VisibleChecked == 990u,
			"GameWorld: every ObjectMatrix translation equals its entity's THIS-FRAME world position");
	}

	Expect(Snapshot != nullptr && IsFiniteMatrix(Snapshot->Camera.ViewMatrix),
		"GameWorld: the snapshot camera ViewMatrix is finite (no NaN / Inf)");
	Expect(Snapshot != nullptr
			&& NearlyEqual(Snapshot->Camera.Position,
				Maho::FVec3{ 0.0f, KWorldPulseRate * TotalDt, 5.0f }, 1e-3f)
			&& NearlyEqual(Snapshot->Camera.FovYRadians, 60.0f * Maho::KDegToRad),
		"GameWorld: the snapshot camera carries THIS frame's pose (PostSimulation phase => no lag)");

	// ── SpawnPrefab: a 3-level hierarchy composed into WORLD transforms (pure CLI) ─────────────
	{
		const Maho::FVec3 Origin{ 10.0f, 5.0f, -20.0f };
		Maho::FPrefabAsset Prefab;
		Prefab.Name = "SandboxHierarchy";
		{
			Maho::FPrefabNode Root;
			Root.Name              = "Root";
			Root.LocalPosition     = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
			Root.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.5f, 0.0f };
			Root.LocalScale        = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
			Prefab.Nodes.push_back(Root);

			Maho::FPrefabNode Child;
			Child.Name               = "Child";
			Child.ParentIndex        = 0;
			Child.LocalPosition      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
			Child.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.25f, 0.0f };
			Child.LocalScale         = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
			Prefab.Nodes.push_back(Child);

			// A node that names a mesh guid no content root indexes: in a CLI process (no Asset scan, no
			// RenderKit) it must STILL become an entity, simply without a render component.
			Maho::FPrefabNode MeshNode;
			MeshNode.Name          = "MeshNode";
			MeshNode.ParentIndex   = 1;
			MeshNode.LocalPosition = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
			MeshNode.MeshGuid      = Maho::FAssetGuid{ 0xA5A5A5A5A5A5A5A5ull, 0x5A5A5A5A5A5A5A5Aull };
			Prefab.Nodes.push_back(MeshNode);
		}

		const std::size_t EntitiesBefore = World->GetEntityCount();
		std::vector<Maho::FEntity> Spawned;
		const bool bSpawned = World->SpawnPrefab(Prefab, Origin, &Spawned);
		Expect(bSpawned && Spawned.size() == 3u,
			"GameWorld: SpawnPrefab instantiated one entity per node (3 nodes -> 3 entities)");
		Expect(World->GetEntityCount() == EntitiesBefore + 3u,
			"GameWorld: the active container grew by exactly the spawned node count");
		if (Spawned.size() == 3u)
		{
			const Maho::FTransformComponent* RootPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[0]);
			const Maho::FTransformComponent* ChildPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[1]);
			const Maho::FTransformComponent* MeshPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[2]);

			Expect(RootPose != nullptr
					&& NearlyEqual(RootPose->Position, Maho::FVec3{ 11.0f, 5.0f, -20.0f }, 1e-4f)
					&& NearlyEqual(RootPose->Scale, Maho::FVec3{ 2.0f, 2.0f, 2.0f }, 1e-4f),
				"GameWorld: the root node is placed at WorldOrigin + its local position");

			// Parent scale (2,2,2) stretches the child's (0,1,0) offset to (0,2,0); the parent's 0.5 rad
			// Y rotation leaves it on the Y axis, so the child's world position is origin + root + 2Y.
			Expect(ChildPose != nullptr
					&& NearlyEqual(ChildPose->Position, Maho::FVec3{ 11.0f, 7.0f, -20.0f }, 1e-3f)
					&& NearlyEqual(ChildPose->RotationEuler.Y, 0.75f, 1e-4f)
					&& NearlyEqual(ChildPose->Scale, Maho::FVec3{ 1.0f, 1.0f, 1.0f }, 1e-4f),
				"GameWorld: the child's WORLD transform composes the parent's scale, rotation and position");

			// The grandchild's +Z local offset is ROTATED by the accumulated 0.75 rad Y rotation.
			const float RotatedX = std::sin(0.75f);
			const float RotatedZ = std::cos(0.75f);
			Expect(MeshPose != nullptr
					&& NearlyEqual(MeshPose->Position,
						Maho::FVec3{ 11.0f + RotatedX, 7.0f, -20.0f + RotatedZ }, 1e-3f),
				"GameWorld: a grandchild's offset is rotated by the composed parent rotation");
			Expect(!World->HasComponent<Maho::FMeshRenderComponent>(Spawned[2]),
				"GameWorld: an unresolvable mesh guid yields a transform-only entity (CLI has no RenderKit)");
		}
		Expect(!World->SpawnPrefab(Maho::FPrefabAsset{}, Origin, nullptr),
			"GameWorld: an empty prefab is rejected without touching the container");
	}

	// ── SetActiveRegistry: the mirror follows the ACTIVE container ─────────────────────────────
	{
		Maho::IECSRegistry* Second = ECS->CreateRegistry("SandboxSecondWorld");
		Expect(Second != nullptr && ECS->GetRegistryCount() == 2u,
			"GameWorld: a second container was created through the ECS factory");
		if (Second != nullptr)
		{
			Expect(World->SetActiveRegistry(Second) && World->GetRegistry() == Second,
				"GameWorld: SetActiveRegistry switched the active container");
			Expect(World->GetEntityCount() == 0u,
				"GameWorld: the new active container is empty (the old one's data did not leak into it)");

			Maho::FVec4 SecondColor{ 0.25f, 0.75f, 1.0f, 1.0f };
			bool bSecondCreated = true;
			for (int Index = 0; Index < KWorldSecondWorldCount; ++Index)
			{
				Maho::FTransformComponent Transform;
				Transform.Position = Maho::FVec3{ static_cast<float>(Index), 0.0f, 0.0f };
				Maho::FMeshRenderComponent Mesh;
				Mesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere);
				Mesh.BaseColor = SecondColor;
				Mesh.bVisible  = true;
				bSecondCreated = bSecondCreated
					&& World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
						   Transform, Mesh)
						.IsValid();
			}
			Expect(bSecondCreated && World->GetEntityCount() == 3u,
				"GameWorld: three entities were created in the SECOND container");

			const std::uint64_t      SwitchFrame = static_cast<std::uint64_t>(KWorldFrameCount) + 1u;
			const Maho::FFrameAdvance SwitchAdv  = System.Advance(SwitchFrame);
			World->BuildFrame(System, SwitchAdv, static_cast<double>(KWorldDt));
			System.Wait();

			std::shared_ptr<const Maho::FRenderSceneSnapshot> Switched =
				Mirror->AcquireLatestSnapshot();
			bool bMirroredSecond = Switched != nullptr
				&& Switched->Primitives.size() == static_cast<std::size_t>(KWorldSecondWorldCount)
				&& Switched->FrameNumber == SwitchFrame;
			if (bMirroredSecond)
			{
				for (const Maho::FRenderPrimitive& Primitive : Switched->Primitives)
				{
					bMirroredSecond = bMirroredSecond
						&& Primitive.BaseColor.X == SecondColor.X
						&& Primitive.BaseColor.Y == SecondColor.Y
						&& Primitive.BaseColor.Z == SecondColor.Z;
				}
			}
			Expect(bMirroredSecond,
				"GameWorld: SceneMirror mirrored the SECOND world's 3 entities after the switch");

			// `nullptr` == "back to the project's own container".
			Expect(World->SetActiveRegistry(nullptr) && World->GetRegistry() == DefaultRegistry
					&& World->GetEntityCount() == static_cast<std::size_t>(KWorldMeshCount) + 1u + 3u,
				"GameWorld: SetActiveRegistry(nullptr) switched back to 'DefaultGameWorld'");

			const std::uint64_t      BackFrame = SwitchFrame + 1u;
			const Maho::FFrameAdvance BackAdv   = System.Advance(BackFrame);
			World->BuildFrame(System, BackAdv, static_cast<double>(KWorldDt));
			System.Wait();

			std::shared_ptr<const Maho::FRenderSceneSnapshot> Back = Mirror->AcquireLatestSnapshot();
			bool bMirroredDefault = Back != nullptr
				&& Back->Primitives.size() == static_cast<std::size_t>(KWorldMeshCount - KWorldHiddenCount)
				&& Back->FrameNumber == BackFrame;
			if (bMirroredDefault)
			{
				for (const Maho::FRenderPrimitive& Primitive : Back->Primitives)
				{
					bMirroredDefault = bMirroredDefault && Primitive.BaseColor.Y == 0.5f;
				}
			}
			Expect(bMirroredDefault,
				"GameWorld: the mirror switched BACK to the default world's 990 primitives");

			Expect(ECS->DestroyRegistry(Second) && ECS->GetRegistryCount() == 1u,
				"GameWorld: the second container was destroyed while the default one survived");
		}
	}

	// ── Empty-world edge case: still publish, with the right frame number ───────────────────────
	World->Clear();
	Expect(World->GetEntityCount() == 0u && World->GetSystemCount() == 3u,
		"GameWorld: Clear drops every entity but keeps the registered systems");

	const std::uint64_t      EmptyFrame = static_cast<std::uint64_t>(KWorldFrameCount) + 5u;
	const Maho::FFrameAdvance EmptyAdv  = System.Advance(EmptyFrame);
	World->BuildFrame(System, EmptyAdv, static_cast<double>(KWorldDt));
	System.Wait();

	std::shared_ptr<const Maho::FRenderSceneSnapshot> EmptySnapshot = Mirror->AcquireLatestSnapshot();
	Expect(EmptySnapshot != nullptr && EmptySnapshot->FrameNumber == EmptyFrame
			&& EmptySnapshot->Primitives.empty(),
		"GameWorld: an empty world (0 entities / 0 cameras) still publishes a valid empty snapshot");

	// ── Teardown ───────────────────────────────────────────────────────────────────────────────
	Expect(World->UnregisterSystem(&PulseSystem) && World->UnregisterSystem(&MotionSystem)
			&& World->GetSystemCount() == 1u,
		"GameWorld: external systems unregistered cleanly, the publisher stays");
	Expect(!World->UnregisterSystem(&PulseSystem),
		"GameWorld: unregistering an unknown system returns false");

	Snapshot.reset();
	EmptySnapshot.reset();
	System.Wait();

	Modules.UninstallAll();
	Expect(Maho::GetGameWorld() == nullptr && Maho::GetSceneMirror() == nullptr
			&& Maho::GetECSService() == nullptr && Modules.InstalledCount() == 0,
		"GameWorld: UninstallAll unloaded every DLL (GameWorld destroyed its default container)");
	System.Shutdown();
}

// ── Step 3.2: declarative UI registry (`UI.dll`) — window-less, GPU-less, ImGui-less ─────────────
//
// The whole point of the split is verified here: `UI.dll` is a pure value registry. It installs with
// NO Platform, NO Render, NO RHI and NO device, so a CLI / server / headless process can declare a UI
// tree and a translator can consume it later. The test also proves the lock discipline under real
// concurrency (writers replacing whole trees while readers snapshot them) and the event round trip.
void TestUIPluginStandalone()
{
	// No worker pool, no task system: the registry owns no async work, which is exactly the property
	// this test asserts (an anonymous plugin that needs nothing but the service registry).
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetUIService() == nullptr, "UI: no IUIService exists before UI.dll is installed");

	const std::array<std::string_view, 1> Batch{ "UI" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("UI"),
		"UI: InstallBatch installed the anonymous UI.dll");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetRHI() == nullptr,
		"UI: no Platform / Render / RHI involved (zero window, zero GPU => CLI / server compatible)");

	Maho::IUIService* UI = Maho::GetUIService();
	Expect(UI != nullptr, "UI: GetUIService() resolved across the DLL boundary without RTTI");
	if (UI == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── Registration ────────────────────────────────────────────────────────────────────────
	Maho::FUIViewDesc Desc;
	Desc.Id          = "Sandbox.HUD";
	Desc.Title       = "Sandbox HUD";
	Desc.RenderScope = "Game";
	Desc.Ownership   = Maho::EUIOwnership::CrossThread;
	Desc.bOverlay    = true;
	Desc.DefaultWidth  = 320.0f;
	Desc.DefaultHeight = 200.0f;

	Expect(UI->RegisterView(Desc), "UI: RegisterView created the view");
	Expect(!UI->RegisterView(Desc), "UI: a duplicate RegisterView is rejected (the id IS the identity)");
	Expect(UI->GetViewCount() == 1, "UI: exactly one view is registered");

	// ── FUIBuilder: a nested value tree, zero ImGui ────────────────────────────────────────
	std::vector<Maho::FUINode> Children;
	{
		Maho::FUIBuilder Builder(Children);
		Builder.ColoredText("MahoV2 Step 3.2", Maho::FVec4{ 1.0f, 0.9f, 0.4f, 1.0f });
		Builder.Checkbox("VSync", "VSync", true);
		Builder.SliderFloat("Speed", "Speed", 0.5f, 0.0f, 2.0f);
		Builder.Image("Thumb", Maho::FRHITextureHandle{}, 64.0f, 64.0f);
		Builder.Image("Fill", Maho::FRHITextureHandle{}, 0.0f, 0.0f, true);
		Builder.Separator();
		Maho::FUINode& Stats = Builder.AddCollapsingHeader("Stats", "Statistics");
		Maho::FUIBuilder(Stats.Children).Text("entities: 200");
		Maho::FUIBuilder(Stats.Children).ProgressBar(0.25f, "25%");
	}

	Expect(Children.size() == 7, "UI: FUIBuilder emitted every root node");
	Expect(Children[0].Type == Maho::EUIWidgetType::Text && Children[0].bHasColorTint,
		"UI: ColoredText produced a tinted Text node");
	Expect(Children[1].Type == Maho::EUIWidgetType::Checkbox && Children[1].BoolValue,
		"UI: Checkbox kept its declared value");
	Expect(Children[2].MinValue == 0.0f && Children[2].MaxValue == 2.0f && Children[2].FloatValue == 0.5f,
		"UI: SliderFloat kept value / range");
	Expect(Children[4].bFillAvailable && !Children[3].bFillAvailable,
		"UI: only the fill Image carries bFillAvailable");
	Expect(Children[6].Type == Maho::EUIWidgetType::CollapsingHeader && Children[6].Children.size() == 2
			&& Children[6].Children[1].Type == Maho::EUIWidgetType::ProgressBar,
		"UI: FUIBuilder nested a subtree through the container node's Children vector");

	Expect(UI->UpdateViewTree("Sandbox.HUD", std::move(Children)),
		"UI: UpdateViewTree replaced the view's tree under the exclusive lock");
	Expect(!UI->UpdateViewTree("No.Such.View", std::vector<Maho::FUINode>{}),
		"UI: UpdateViewTree on an unknown view fails instead of materialising one");

	// ── Snapshot + scope filtering ─────────────────────────────────────────────────────────
	std::vector<Maho::FUIViewSnapshot> Views;
	UI->SnapshotViewsForScope("Game", Views);
	Expect(Views.size() == 1 && Views[0].Desc.Id == "Sandbox.HUD" && Views[0].Children.size() == 7,
		"UI: SnapshotViewsForScope(\"Game\") returned the whole tree");
	Expect(Views.size() == 1 && Views[0].Children[6].Children.size() == 2,
		"UI: the snapshot preserved NESTED children (deep copy, not a shallow header)");

	Views.clear();
	UI->SnapshotViewsForScope("Editor", Views);
	Expect(Views.empty(), "UI: a foreign render scope does not see the Game view");

	Views.clear();
	UI->SnapshotViewsForScope("", Views);
	Expect(Views.size() == 1, "UI: an empty render scope selects every view");

	Expect(UI->SetViewVisible("Sandbox.HUD", false), "UI: SetViewVisible(false) was accepted");
	Views.clear();
	UI->SnapshotViewsForScope("Game", Views);
	Expect(Views.empty(), "UI: an invisible view is never snapshotted");
	Expect(!UI->SetViewVisible("No.Such.View", true), "UI: SetViewVisible on an unknown view fails");
	Expect(UI->SetViewVisible("Sandbox.HUD", true), "UI: SetViewVisible(true) restored the view");

	// ── Event round trip (PushEvent -> DrainEvents) ───────────────────────────────────────
	Maho::FUIEvent Clicked;
	Clicked.Type   = Maho::EUIEventType::Clicked;
	Clicked.ViewId = "Sandbox.HUD";
	Clicked.NodeId = "ButtonA";
	UI->PushEvent(Clicked);

	Maho::FUIEvent Toggled;
	Toggled.Type      = Maho::EUIEventType::BoolChanged;
	Toggled.ViewId    = "Sandbox.HUD";
	Toggled.NodeId    = "VSync";
	Toggled.BoolValue = false;
	UI->PushEvent(Toggled);

	Maho::FUIEvent Dragged;
	Dragged.Type       = Maho::EUIEventType::FloatChanged;
	Dragged.ViewId     = "Sandbox.HUD";
	Dragged.NodeId     = "Speed";
	Dragged.FloatValue = 0.75f;
	UI->PushEvent(Dragged);

	std::vector<Maho::FUIEvent> Events;
	UI->DrainEvents("Sandbox.HUD", Events);
	Expect(Events.size() == 3, "UI: DrainEvents returned every queued interaction");
	Expect(Events.size() == 3 && Events[0].Type == Maho::EUIEventType::Clicked
			&& Events[0].NodeId == "ButtonA",
		"UI: the queue preserved FIFO order and the node identity");
	Expect(Events.size() == 3 && Events[1].Type == Maho::EUIEventType::BoolChanged
			&& !Events[1].BoolValue,
		"UI: a BoolChanged event round-tripped its payload");
	Expect(Events.size() == 3 && Events[2].FloatValue == 0.75f,
		"UI: a FloatChanged event round-tripped its payload");

	Events.clear();
	UI->DrainEvents("Sandbox.HUD", Events);
	Expect(Events.empty(), "UI: DrainEvents drains exactly once (no replay, no duplication)");

	// The event queue must work BEFORE the application ever registers a view: materialising a queue on
	// demand is what lets an interaction that names a not-yet-existing id still be delivered later.
	Maho::FUIEvent Early;
	Early.Type   = Maho::EUIEventType::Clicked;
	Early.ViewId = "Sandbox.NotRegisteredYet";
	Early.NodeId = "Future.Button";
	UI->PushEvent(Early);
	Events.clear();
	UI->DrainEvents("Sandbox.NotRegisteredYet", Events);
	Expect(Events.size() == 1 && Events[0].NodeId == "Future.Button",
		"UI: an event for a NOT-yet-registered view id still delivers (queue materialised on demand)");

	// ── Concurrency: writers replace whole trees while readers snapshot them ──────────────
	//
	// The readers below assert that EVERY snapshot is a complete "row" tree. The view currently holds
	// the 7-node mixed-type tree published further up, which is a perfectly legal snapshot but not one
	// those assertions describe -- and a reader thread can win the race against writer #0's first
	// update, observing it. Publishing a seed in the same shape the writers produce makes the assertion
	// about the WRITERS (never about a torn tree) instead of a coin flip against a stale initial state.
	{
		std::vector<Maho::FUINode> Seed;
		Maho::FUIBuilder           SeedBuilder(Seed);
		SeedBuilder.Text("row");
		Expect(UI->UpdateViewTree("Sandbox.HUD", std::move(Seed)),
			"UI: the concurrency fixture published a seed tree of the shape the readers assert");
	}

	constexpr int KWriterThreads  = 4;
	constexpr int KReaderThreads  = 4;
	constexpr int KIterations     = 200;
	constexpr int KMaxTreeNodes   = 8;

	std::atomic<int> SuccessfulSnapshots{ 0 };
	std::atomic<int> TornSnapshots{ 0 };
	std::atomic<int> DrainedEvents{ 0 };

	std::vector<std::thread> Threads;
	Threads.reserve(static_cast<std::size_t>(KWriterThreads + KReaderThreads));

	for (int Writer = 0; Writer < KWriterThreads; ++Writer)
	{
		Threads.emplace_back([UI, Writer]()
		{
			for (int Iteration = 0; Iteration < KIterations; ++Iteration)
			{
				const int NodeCount = 1 + ((Iteration + Writer) % KMaxTreeNodes);

				std::vector<Maho::FUINode> Tree;
				Maho::FUIBuilder           Builder(Tree);
				for (int Node = 0; Node < NodeCount; ++Node)
				{
					Builder.Text("row");
				}
				(void)UI->UpdateViewTree("Sandbox.HUD", std::move(Tree));

				Maho::FUIEvent Event;
				Event.Type   = Maho::EUIEventType::Clicked;
				Event.ViewId = "Sandbox.HUD";
				Event.NodeId = "row";
				UI->PushEvent(Event);
			}
		});
	}

	for (int Reader = 0; Reader < KReaderThreads; ++Reader)
	{
		Threads.emplace_back([UI, &SuccessfulSnapshots, &TornSnapshots, &DrainedEvents]()
		{
			for (int Iteration = 0; Iteration < KIterations; ++Iteration)
			{
				std::vector<Maho::FUIViewSnapshot> Snapshots;
				UI->SnapshotViewsForScope("Game", Snapshots);

				bool bConsistent = (Snapshots.size() == 1);
				if (bConsistent)
				{
					const std::size_t Count = Snapshots[0].Children.size();
					bConsistent = (Count >= 1 && Count <= static_cast<std::size_t>(KMaxTreeNodes));
					for (const Maho::FUINode& Node : Snapshots[0].Children)
					{
						// A torn tree would show a node from two different writes (label or ordering).
						bConsistent = bConsistent && Node.Type == Maho::EUIWidgetType::Text
							&& Node.Label == "row";
					}
				}

				if (bConsistent)
				{
					++SuccessfulSnapshots;
				}
				else
				{
					++TornSnapshots;
				}

				std::vector<Maho::FUIEvent> Drained;
				UI->DrainEvents("Sandbox.HUD", Drained);
				DrainedEvents += static_cast<int>(Drained.size());
				(void)UI->GetViewCount();
			}
		});
	}

	for (std::thread& Thread : Threads)
	{
		Thread.join();
	}

	Expect(TornSnapshots.load() == 0,
		"UI: 4 writers + 4 readers over 200 iterations never produced a torn snapshot");
	Expect(SuccessfulSnapshots.load() == KReaderThreads * KIterations,
		"UI: every concurrent snapshot succeeded (the shared lock really is shared)");
	Expect(DrainedEvents.load() > 0,
		"UI: concurrent PushEvent / DrainEvents round-tripped interactions");

	// ── Teardown ───────────────────────────────────────────────────────────────────────────
	Expect(UI->GetViewCount() == 1, "UI: the view survived the concurrent stress");
	Expect(UI->UnregisterView("Sandbox.HUD"), "UI: UnregisterView dropped the view");
	Expect(UI->GetViewCount() == 0 && !UI->UnregisterView("Sandbox.HUD"),
		"UI: a second UnregisterView reports the id is already gone");
	Views.clear();
	UI->SnapshotViewsForScope("", Views);
	Expect(Views.empty(), "UI: no view survives the unregister");

	Modules.UninstallAll();
	Expect(Maho::GetUIService() == nullptr && Modules.InstalledCount() == 0,
		"UI: UninstallAll unloaded UI.dll and dropped the IUIService");
}

// ── M3.5: the GENERIC asset system, exercised against a pure-CLI, Asset-only host ────────────────
//
// NO Platform, NO RHI, NO Render is installed here -- and that is the assertion, not an accident: the
// asset plugin is a pure CPU layer (bytes in, codec, payload out), so a window-less / Vulkan-less CLI
// process can install it and use the WHOLE pipeline. What this test proves:
//   1. `TAssetCodec<FCustomLevelManifest>` (a type defined in THIS file) round-trips through the
//      asynchronous export -> import path, field for field -- `Asset.dll` never saw the type;
//   2. a REAL PNG and a REAL OBJ are written by the plugin's own encoders and read back
//      pixel-exact / vertex-exact (real WIC, real Wavefront text);
//   3. the type token guards `Get<T>` (a wrong-type query answers `nullptr`, never a cast);
//   4. `ReleasePayload` drops the CPU bulk while keeping the catalog entry, `ReleaseAsset` invalidates
//      the handle and bumps the generation, and `PumpCompleted(&Out)` publishes each asset exactly once;
//   5. the plugin unloads cleanly after every payload was released (the `@warning` contract).
void TestGenericAssetPluginStandalone()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetAssetService() == nullptr, "Asset: no IAssetService exists before Asset.dll is installed");

	// Deliberately unordered: `Asset` first although it depends on Log / Name / Paths (and `Log` on
	// `Config`). Note that NONE of them is required for a path to work -- an Asset-only host resolves a
	// plain relative / absolute path without `IPaths` -- they are simply the batch the other test groups
	// already use.
	const std::array<std::string_view, 5> Batch{ "Asset", "Log", "Name", "Paths", "Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset"),
		"Asset: InstallBatch installed the anonymous Asset.dll (scrambled dependency order)");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr,
		"Asset: no Platform / RHI / Render involved (pure CPU => CLI / server compatible)");
	Expect(Maho::GetStandardAssetCodecs() == nullptr,
		"Asset: ONLY Asset.dll is installed -- the standard codecs are a SEPARATE project-side plugin");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Asset: GetAssetService() resolved across the DLL boundary without RTTI");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Asset: Initialize started the AssetIO thread");

	// The executable's own `Saved/` tree: a directory this process provably may write (the plugin DLLs
	// are loaded from next to it), unlike `%TEMP%`, which some sandboxes hand out as an 8.3 short path.
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "GenericAssetTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "GenericAssetTest";
	}
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Asset: the temporary GenericAssetTest directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// ── 1) A CUSTOM type Asset.dll has never seen: async export -> async import -> field-exact ────
	const std::filesystem::path CustomPath = Base / "MahoV2_M35_CustomLevel.maho";
	const FCustomLevelManifest  ManifestSource{ "MahoV2 M3.5 generic codec", 4242,
		{ 0.5f, 1.25f, -3.5f, 1.0e-7f, 123456.5f } };

	const Maho::FAssetExportHandle CustomExport =
		Asset->ExportAsync<FCustomLevelManifest>(ToUtf8(CustomPath), ManifestSource);
	Expect(CustomExport.IsValid(), "Asset: ExportAsync<FCustomLevelManifest> was queued");
	Expect(Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Pending
			|| Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the custom export starts Pending (the write happens on the AssetIO thread)");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the custom export finished (WaitForAll is the barrier)");
	Expect(std::filesystem::exists(CustomPath, ErrorCode)
			&& std::filesystem::file_size(CustomPath, ErrorCode) > 0,
		"Asset: the exported custom asset exists on disk and is non-empty");
	Expect(Asset->GetExportState(Maho::FAssetExportHandle{}) == Maho::EAssetExportState::Invalid,
		"Asset: an unknown export id reads back as Invalid");

	{
		// The file really is OUR codec's byte format (`MLMF` magic), not something the plugin invented.
		std::ifstream File(CustomPath, std::ios::binary);
		std::array<char, 4> Magic{};
		File.read(Magic.data(), 4);
		Expect(!File.fail() && Magic[0] == 'M' && Magic[1] == 'L' && Magic[2] == 'M' && Magic[3] == 'F',
			"Asset: the custom bytes were produced by the TEST's own encoder (MLMF header)");
	}

	const Maho::FAssetHandle CustomHandle =
		Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath));
	Expect(CustomHandle.IsValid(), "Asset: ImportAsync<FCustomLevelManifest> returned a live handle");
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Loading,
		"Asset: an import is Loading until the frame-safe pump publishes it");
	Asset->WaitForAll();
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the custom import completed (Ready)");
	Expect(Asset->GetTypeId(CustomHandle) == Maho::TypeToken<FCustomLevelManifest>(),
		"Asset: the slot carries the caller's own type token");

	const std::shared_ptr<const FCustomLevelManifest> LoadedManifest =
		Asset->Get<FCustomLevelManifest>(CustomHandle);
	Expect(LoadedManifest != nullptr, "Asset: Get<FCustomLevelManifest> returned the typed payload");
	if (LoadedManifest != nullptr)
	{
		Expect(LoadedManifest->Title == ManifestSource.Title && LoadedManifest->Seed == ManifestSource.Seed
				&& LoadedManifest->Weights == ManifestSource.Weights,
			"Asset: every custom field round-tripped exactly (the plugin never saw the type)");
	}
	Expect(Asset->Get<Maho::FTexture2DAsset>(CustomHandle) == nullptr,
		"Asset: a wrong-type Get<FTexture2DAsset> returns nullptr (the token decides, never a cast)");
	Expect(Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath)) == CustomHandle,
		"Asset: a repeated import of the same (path, type) is idempotent (same handle, no second decode)");
	Expect(Asset->Find<FCustomLevelManifest>(ToUtf8(CustomPath)) == CustomHandle,
		"Asset: Find<FCustomLevelManifest> resolves the live handle by path");
	Expect(!Asset->Find<Maho::FTexture2DAsset>(ToUtf8(CustomPath)).IsValid(),
		"Asset: Find<T> is type-scoped (a texture lookup cannot see the custom asset)");

	// The pure-mechanism proof is complete: a CUSTOM type round-tripped without StandardAssets ever being
	// loaded. Now install it on demand; every PNG / OBJ test below goes through its codecs.
	Expect(Modules.Install("StandardAssets") && Modules.IsInstalled("StandardAssets"),
		"Asset: StandardAssets.dll installed on demand (PNG / OBJ codecs now available)");
	Expect(Maho::GetStandardAssetCodecs() != nullptr,
		"Asset: GetStandardAssetCodecs() resolved the project-side codec service");

	// ── 2) A REAL PNG: export -> import -> pixel-exact, then ReleasePayload ────────────────────────
	const std::filesystem::path PngPath = Base / "MahoV2_M35_Texture.png";
	const Maho::FTexture2DAsset SourceTexture = Maho::MakeGradientTextureAsset(48, 32);
	const Maho::FAssetExportHandle PngExport =
		Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath), SourceTexture);
	Expect(PngExport.IsValid(), "Asset: ExportAsync<FTexture2DAsset> was queued");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(PngExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the PNG export finished (WIC encoder, real PNG bytes)");

	{
		// A genuine PNG signature: the plugin encoded a real image, it did not dump the struct.
		std::ifstream              File(PngPath, std::ios::binary);
		std::array<std::uint8_t, 8> Signature{};
		File.read(reinterpret_cast<char*>(Signature.data()), 8);
		const std::array<std::uint8_t, 8> PngSignature{ 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
		Expect(!File.fail() && Signature == PngSignature,
			"Asset: ExportAsync<FTexture2DAsset> produced a spec-conformant PNG (0x89 'PNG' signature)");
	}

	const Maho::FAssetHandle TextureHandle =
		Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath));
	Expect(TextureHandle.IsValid(), "Asset: ImportAsync<FTexture2DAsset> returned a live handle");
	Asset->WaitForAll();
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the PNG finished decoding into a Ready texture with NO GPU involved");

	const std::shared_ptr<const Maho::FTexture2DAsset> ImportedTexture =
		Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
	Expect(ImportedTexture != nullptr, "Asset: Get<FTexture2DAsset> returned the decoded pixels");
	Expect(ImportedTexture != nullptr && ImportedTexture->Width == SourceTexture.Width
			&& ImportedTexture->Height == SourceTexture.Height
			&& ImportedTexture->Rgba8 == SourceTexture.Rgba8,
		"Asset: the imported PNG is PIXEL-IDENTICAL to the exported texture");

	const std::vector<Maho::FAssetInfo> BeforeRelease = Asset->ListAssets();
	bool bPayloadListed = false;
	for (const Maho::FAssetInfo& Info : BeforeRelease)
	{
		if (Info.Handle == TextureHandle)
		{
			bPayloadListed = Info.bHasPayload;
		}
	}
	Expect(bPayloadListed, "Asset: ListAssets reports bHasPayload == true before the release");

	Expect(Asset->ReleasePayload(TextureHandle),
		"Asset: ReleasePayload dropped the decoded pixel block (the GPU consumer would do this)");
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready
			&& Asset->Get<Maho::FTexture2DAsset>(TextureHandle) == nullptr,
		"Asset: the handle stays valid and Ready, but the CPU payload is gone");
	Expect(!Asset->ReleasePayload(TextureHandle),
		"Asset: a second ReleasePayload reports there is nothing left to drop");

	{
		const std::vector<Maho::FAssetInfo> AfterRelease = Asset->ListAssets();
		bool bSlotFound   = false;
		bool bHasPayload  = true;
		for (const Maho::FAssetInfo& Info : AfterRelease)
		{
			if (Info.Handle == TextureHandle)
			{
				bSlotFound  = true;
				bHasPayload = Info.bHasPayload;
			}
		}
		Expect(bSlotFound && !bHasPayload,
			"Asset: ListAssets reports bHasPayload == false after the release (catalog entry survives)");
	}
	Expect(Asset->GetAssetCount() == 2,
		"Asset: two live slots remain at this point (the custom manifest + the PNG)");

	// ── 3) A REAL OBJ: export -> import -> vertex-exact ───────────────────────────────────────────
	const std::filesystem::path  ObjPath    = Base / "MahoV2_M35_Mesh.obj";
	const Maho::FStaticMeshAsset SourceMesh = Maho::MakePyramidMeshAsset();
	const Maho::FAssetExportHandle ObjExport =
		Asset->ExportAsync<Maho::FStaticMeshAsset>(ToUtf8(ObjPath), SourceMesh);
	Expect(ObjExport.IsValid(), "Asset: ExportAsync<FStaticMeshAsset> was queued");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(ObjExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the OBJ export finished (Wavefront writer)");
	{
		std::ifstream File(ObjPath, std::ios::binary);
		std::string   Header;
		std::getline(File, Header);
		Expect(!File.fail() && Header.rfind("# Maho", 0) == 0,
			"Asset: the exported mesh is real Wavefront text (a '# Maho...' comment header)");
	}

	const Maho::FAssetHandle MeshHandle = Asset->ImportAsync<Maho::FStaticMeshAsset>(ToUtf8(ObjPath));
	Expect(MeshHandle.IsValid(), "Asset: ImportAsync<FStaticMeshAsset> returned a live handle");
	Asset->WaitForAll();
	Expect(Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the OBJ finished parsing into a Ready static mesh with NO GPU involved");

	const std::shared_ptr<const Maho::FStaticMeshAsset> ImportedMesh =
		Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
	bool bMeshExact = ImportedMesh != nullptr
		&& ImportedMesh->Positions.size() == SourceMesh.Positions.size()
		&& ImportedMesh->Normals.size() == SourceMesh.Normals.size()
		&& ImportedMesh->UV0.size() == SourceMesh.UV0.size()
		&& ImportedMesh->Indices == SourceMesh.Indices;
	if (bMeshExact)
	{
		for (std::size_t Index = 0; Index < SourceMesh.Positions.size(); ++Index)
		{
			const Maho::FVec3& LeftPosition  = ImportedMesh->Positions[Index];
			const Maho::FVec3& RightPosition = SourceMesh.Positions[Index];
			const Maho::FVec3& LeftNormal    = ImportedMesh->Normals[Index];
			const Maho::FVec3& RightNormal   = SourceMesh.Normals[Index];
			const Maho::FVec2& LeftUv        = ImportedMesh->UV0[Index];
			const Maho::FVec2& RightUv       = SourceMesh.UV0[Index];
			bMeshExact = bMeshExact
				&& LeftPosition.X == RightPosition.X && LeftPosition.Y == RightPosition.Y
				&& LeftPosition.Z == RightPosition.Z && LeftNormal.X == RightNormal.X
				&& LeftNormal.Y == RightNormal.Y && LeftNormal.Z == RightNormal.Z
				&& LeftUv.X == RightUv.X && LeftUv.Y == RightUv.Y;
		}
	}
	Expect(bMeshExact,
		"Asset: the imported OBJ reproduces every position / normal / uv stream and every index");
	Expect(ImportedMesh != nullptr && ImportedMesh->Tangents.empty() && !SourceMesh.Tangents.empty(),
		"Asset: the .obj text format drops the tangent stream (only .masset v2 preserves it)");

	// ── 4) Asynchrony + the pump's newly-ready sink ───────────────────────────────────────────────
	const std::filesystem::path PngPath2 = Base / "MahoV2_M35_Texture2.png";
	Expect(Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath2), SourceTexture).IsValid(),
		"Asset: a second PNG export was queued");
	Asset->WaitForAll();

	const Maho::FAssetHandle LateHandle = Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath2));
	Expect(LateHandle.IsValid() && Asset->GetState(LateHandle) == Maho::EAssetLoadState::Loading,
		"Asset: the import is still Loading (only PumpCompleted publishes a finished decode)");

	std::vector<Maho::FAssetHandle> NewlyReady;
	for (int Spin = 0; Spin < 400 && Asset->GetState(LateHandle) != Maho::EAssetLoadState::Ready; ++Spin)
	{
		Asset->PumpCompleted(&NewlyReady);
		if (Asset->GetState(LateHandle) != Maho::EAssetLoadState::Ready)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	Expect(Asset->GetState(LateHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the concurrent import reached Ready through PumpCompleted (not WaitForAll)");
	Expect(NewlyReady.size() == 1 && NewlyReady.front() == LateHandle,
		"Asset: PumpCompleted(&Out) published the newly ready handle exactly once");
	Asset->PumpCompleted(&NewlyReady);
	Expect(NewlyReady.size() == 1,
		"Asset: a following pump publishes nothing again (each asset is announced once)");

	// ── 5) Slot lifetime: ReleaseAsset invalidates the handle and bumps the generation ───────────
	const std::size_t CountBeforeRelease = Asset->GetAssetCount();
	Expect(Asset->ReleaseAsset(CustomHandle), "Asset: ReleaseAsset destroyed the custom asset slot");
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetTypeId(CustomHandle) == nullptr
			&& Asset->Get<FCustomLevelManifest>(CustomHandle) == nullptr,
		"Asset: the released handle reads back as Invalid (type token gone too)");
	Expect(!Asset->ReleaseAsset(CustomHandle),
		"Asset: releasing the same handle twice fails instead of double-freeing the slot");
	Expect(Asset->GetAssetCount() == CountBeforeRelease - 1u, "Asset: the catalog shrank by exactly one slot");
	Expect(Asset->Find<FCustomLevelManifest>(ToUtf8(CustomPath)) != CustomHandle,
		"Asset: the path no longer resolves to the released handle");

	// A fresh import after the release must be a NEW generation, not a resurrected slot.
	const Maho::FAssetHandle Reimported = Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath));
	Expect(Reimported.IsValid() && Reimported != CustomHandle,
		"Asset: a re-import after the release allocated a NEW handle (generation semantics)");
	Asset->WaitForAll();
	Expect(Asset->GetState(Reimported) == Maho::EAssetLoadState::Ready
			&& Asset->Get<FCustomLevelManifest>(Reimported) != nullptr,
		"Asset: the re-imported custom asset is fully usable again");
	Expect(Asset->ReleaseAsset(Reimported), "Asset: the re-imported slot was released cleanly");

	// ── 6) Teardown: every payload dropped BEFORE the module is unloaded ─────────────────────────
	Expect(Asset->GetAssetCount() >= 3, "Asset: the surviving slots are the PNG(s) + the OBJ");
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "Asset: Shutdown released every slot (and therefore every payload)");

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Asset: UninstallAll unloaded Asset.dll after every payload was dropped (no dangling deleter)");

	// Leave no test artefacts behind (the next run must not depend on this one).
	std::error_code CleanupError;
	(void)std::filesystem::remove(CustomPath, CleanupError);
	(void)std::filesystem::remove(PngPath, CleanupError);
	(void)std::filesystem::remove(PngPath2, CleanupError);
	(void)std::filesystem::remove(ObjPath, CleanupError);
	Expect(!std::filesystem::exists(CustomPath, CleanupError)
			&& !std::filesystem::exists(PngPath, CleanupError)
			&& !std::filesystem::exists(PngPath2, CleanupError)
			&& !std::filesystem::exists(ObjPath, CleanupError),
		"Asset: every temporary file was removed");
}

// ── Step 4.1: `.masset` container + stb_image + GUID registry, against the same CLI-only host ────
//
// The two format writers below exist because `stb_image_write` only emits PNG: a TGA and a BMP have to
// be produced by hand to prove the DECODER really understands them (and not merely that the encoder and
// decoder share a bug). Both are the simplest legal variant of their format -- uncompressed 24-bit.

/// @brief Writes an uncompressed 24-bit TGA (top-left origin) from an RGBA8 texture.
[[nodiscard]] std::vector<std::byte> MakeTgaBytes(const Maho::FTexture2DAsset& Texture)
{
	const std::uint32_t Width  = Texture.Width;
	const std::uint32_t Height = Texture.Height;

	std::vector<std::byte> Bytes(18u + static_cast<std::size_t>(Width) * Height * 3u);
	Bytes[2]  = std::byte{ 2 };  // image type: uncompressed true colour
	Bytes[12] = static_cast<std::byte>(Width & 0xFFu);
	Bytes[13] = static_cast<std::byte>((Width >> 8) & 0xFFu);
	Bytes[14] = static_cast<std::byte>(Height & 0xFFu);
	Bytes[15] = static_cast<std::byte>((Height >> 8) & 0xFFu);
	Bytes[16] = std::byte{ 24 }; // bits per pixel
	Bytes[17] = std::byte{ 0x20 }; // bit 5: rows are stored top-to-bottom

	std::size_t Cursor = 18;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Texel = (static_cast<std::size_t>(Y) * Width + X) * 4u;
			Bytes[Cursor++] = Texture.Rgba8[Texel + 2]; // B
			Bytes[Cursor++] = Texture.Rgba8[Texel + 1]; // G
			Bytes[Cursor++] = Texture.Rgba8[Texel + 0]; // R
		}
	}
	return Bytes;
}

/// @brief Writes a 24-bit (bottom-up) BMP from an RGBA8 texture.
[[nodiscard]] std::vector<std::byte> MakeBmpBytes(const Maho::FTexture2DAsset& Texture)
{
	const std::uint32_t Width      = Texture.Width;
	const std::uint32_t Height     = Texture.Height;
	const std::uint32_t RowStride  = ((Width * 3u) + 3u) & ~3u;
	const std::uint32_t ImageBytes = RowStride * Height;
	const std::uint32_t FileBytes  = 54u + ImageBytes;

	std::vector<std::byte> Bytes(FileBytes, std::byte{ 0 });

	const auto WriteU32 = [&Bytes](std::size_t Offset, std::uint32_t Value)
	{
		Bytes[Offset + 0] = static_cast<std::byte>(Value & 0xFFu);
		Bytes[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xFFu);
		Bytes[Offset + 2] = static_cast<std::byte>((Value >> 16) & 0xFFu);
		Bytes[Offset + 3] = static_cast<std::byte>((Value >> 24) & 0xFFu);
	};
	const auto WriteU16 = [&Bytes](std::size_t Offset, std::uint16_t Value)
	{
		Bytes[Offset + 0] = static_cast<std::byte>(Value & 0xFFu);
		Bytes[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xFFu);
	};

	Bytes[0] = std::byte{ 'B' };
	Bytes[1] = std::byte{ 'M' };
	WriteU32(2, FileBytes);   // file size
	WriteU32(10, 54u);        // pixel data offset
	WriteU32(14, 40u);        // DIB header size
	WriteU32(18, Width);
	WriteU32(22, Height);     // positive height == bottom-up rows
	WriteU16(26, 1u);         // planes
	WriteU16(28, 24u);        // bits per pixel
	WriteU32(34, ImageBytes); // image size
	WriteU32(38, 2835u);      // 72 DPI
	WriteU32(42, 2835u);

	for (std::uint32_t Row = 0; Row < Height; ++Row)
	{
		const std::uint32_t SourceY = Height - 1u - Row;
		std::size_t         Cursor  = 54u + static_cast<std::size_t>(Row) * RowStride;
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Texel = (static_cast<std::size_t>(SourceY) * Width + X) * 4u;
			Bytes[Cursor++] = Texture.Rgba8[Texel + 2]; // B
			Bytes[Cursor++] = Texture.Rgba8[Texel + 1]; // G
			Bytes[Cursor++] = Texture.Rgba8[Texel + 0]; // R
		}
	}
	return Bytes;
}

/// @brief Step 4.1 (M4): the `.masset` unified container, `FAssetGuid`, the content-root registry and
///        the `stb_image` decoder -- all in a pure CLI, no-GPU, no-window process.
///
/// What this proves, end to end:
///   1. `stb_image` decodes PNG, TGA and BMP into the engine's canonical RGBA8, pixel-exactly;
///   2. `PackMasset` / `UnpackMassetHeader` / `UnpackMassetPayload` round-trip a header + payload, and
///      the header parses from a PREFIX of the file (that is what makes the registry scan cheap);
///   3. a texture, material, mesh and prefab written as `.masset` are all indexed by
///      `ScanContentRoot` and loaded back BY GUID with zero text/PNG parsing;
///   4. after the `.masset` file is MOVED, a re-scan follows it and `ImportByGuidAsync` still resolves
///      the same identity to the new path -- the property that keeps a scene reference valid.
void TestMassetContainerStandalone()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 6> Batch{ "Asset", "StandardAssets", "Log", "Name", "Paths",
		"Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset")
			&& Modules.IsInstalled("StandardAssets"),
		"Masset: InstallBatch installed Asset.dll + the project-side StandardAssets.dll");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Masset: GetAssetService() resolved across the DLL boundary");
	Maho::IStandardAssetCodecService* Codecs = Maho::GetStandardAssetCodecs();
	Expect(Codecs != nullptr, "Masset: IStandardAssetCodecService resolved across the DLL boundary");
	if (Asset == nullptr || Codecs == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Masset: Initialize started the AssetIO thread");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "MassetTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "MassetTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Masset: the temporary MassetTest directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// ── 1) FAssetGuid: deterministic, hex round-trippable, invalid on garbage ────────────────────
	const Maho::FAssetGuid GuidTexture   = Maho::MakeDeterministicGuid("MassetTest/SM_Body");
	const Maho::FAssetGuid GuidTexture2  = Maho::MakeDeterministicGuid("MassetTest/SM_Body");
	const Maho::FAssetGuid GuidDifferent = Maho::MakeDeterministicGuid("MassetTest/SM_Head");
	Expect(GuidTexture.IsValid() && GuidTexture == GuidTexture2 && GuidTexture != GuidDifferent,
		"Masset: MakeDeterministicGuid is stable per seed and distinct across seeds");

	const std::string Hex = Maho::GuidToString(GuidTexture);
	Maho::FAssetGuid  Parsed;
	Expect(Hex.size() == 32u && Maho::ParseGuid(Hex, Parsed) && Parsed == GuidTexture,
		"Masset: GuidToString / ParseGuid round-trip the 128-bit identity");
	const std::string Dashed = Hex.substr(0, 8) + "-" + Hex.substr(8, 4) + "-" + Hex.substr(12, 4)
		+ "-" + Hex.substr(16, 4) + "-" + Hex.substr(20, 12);
	Maho::FAssetGuid DashedParsed;
	Expect(Maho::ParseGuid(Dashed, DashedParsed) && DashedParsed == GuidTexture,
		"Masset: the UUID spelling (with '-') parses to the same identity");
	Maho::FAssetGuid Untouched{ 1, 2 };
	Expect(!Maho::ParseGuid("not-a-guid", Untouched) && !Maho::ParseGuid("00", Untouched)
			&& Untouched.High == 1 && Untouched.Low == 2,
		"Masset: ParseGuid rejects a malformed string without touching the output");

	// ── 2) stb_image: PNG (stb_image_write), TGA and BMP (hand-written), pixel-exact ─────────────
	const Maho::FTexture2DAsset SourceTexture = Maho::MakeGradientTextureAsset(16, 8);
	std::uint32_t               Width  = 0;
	std::uint32_t               Height = 0;
	std::vector<std::byte>      Rgba8;

	std::vector<std::byte> PngBytes;
	Expect(Codecs->EncodePngBytes(SourceTexture.Width, SourceTexture.Height, SourceTexture.Rgba8,
			PngBytes)
			&& PngBytes.size() > 8u
			&& static_cast<char>(PngBytes[1]) == 'P' && static_cast<char>(PngBytes[2]) == 'N',
		"Masset: stb_image_write produced a real PNG (0x89 'PNG' signature)");

	Expect(Codecs->DecodeImageBytes(PngBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded the PNG back PIXEL-EXACT");

	const std::vector<std::byte> TgaBytes = MakeTgaBytes(SourceTexture);
	Expect(Codecs->DecodeImageBytes(TgaBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded an uncompressed 24-bit TGA pixel-exact (BGR -> RGBA)");

	const std::vector<std::byte> BmpBytes = MakeBmpBytes(SourceTexture);
	Expect(Codecs->DecodeImageBytes(BmpBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded a 24-bit bottom-up BMP pixel-exact (BGR -> RGBA)");

	Expect(!Codecs->DecodeImageBytes(std::span<const std::byte>(TgaBytes.data(), 12u), Width, Height,
			Rgba8)
			&& Width == 0 && Rgba8.empty(),
		"Masset: a truncated image is rejected and the outputs are cleared");

	// ── 3) The container itself: pack, header-prefix parse, payload round trip ───────────────────
	Maho::FMassetHeader Header;
	Header.Guid         = GuidTexture;
	Header.TypeName     = "FUnitTestAsset";
	Header.Dependencies = { GuidDifferent };

	const std::array<std::byte, 5> Payload = { std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 },
		std::byte{ 4 }, std::byte{ 5 } };
	std::vector<std::byte> ContainerBytes;
	Expect(Maho::PackMasset(Header, Payload, ContainerBytes) && Maho::IsMassetBytes(ContainerBytes),
		"Masset: PackMasset wrote a 'MAST' container");

	Maho::FMassetHeader UnpackedHeader;
	std::size_t         PayloadOffset = 0;
	const std::size_t   PrefixBytes   = (std::min)(ContainerBytes.size(), static_cast<std::size_t>(96));
	Expect(Maho::UnpackMassetHeader(
			std::span<const std::byte>(ContainerBytes.data(), (std::min)(ContainerBytes.size(),
				PrefixBytes)),
			UnpackedHeader, PayloadOffset)
			&& UnpackedHeader.Guid == GuidTexture && UnpackedHeader.TypeName == "FUnitTestAsset"
			&& UnpackedHeader.Dependencies.size() == 1u
			&& UnpackedHeader.Dependencies.front() == GuidDifferent,
		"Masset: UnpackMassetHeader parsed guid / type / dependency edges");

	std::span<const std::byte> UnpackedPayload;
	Expect(Maho::UnpackMassetPayload(ContainerBytes, UnpackedHeader, UnpackedPayload)
			&& UnpackedPayload.size() == Payload.size()
			&& std::equal(Payload.begin(), Payload.end(), UnpackedPayload.begin()),
		"Masset: UnpackMassetPayload returned exactly the packed payload bytes");

	Expect(!Maho::UnpackMassetPayload(
			std::span<const std::byte>(ContainerBytes.data(), ContainerBytes.size() - 1u),
			UnpackedHeader, UnpackedPayload),
		"Masset: a truncated payload is rejected instead of read past the end");
	Expect(!Maho::IsMassetBytes(std::span<const std::byte>(PngBytes.data(), 4u)),
		"Masset: a PNG is not mistaken for a container");

	// ── 4) Write the four asset kinds as `.masset`, then index the content root ─────────────────
	const Maho::FAssetGuid MaterialGuid = Maho::MakeDeterministicGuid("MassetTest/M_Body");
	const Maho::FAssetGuid MeshGuid     = Maho::MakeDeterministicGuid("MassetTest/SM_BodyMesh");
	const Maho::FAssetGuid PrefabGuid   = Maho::MakeDeterministicGuid("MassetTest/PF_Body");

	Maho::FMaterialAsset SourceMaterial;
	SourceMaterial.Name              = "BodyMaterial";
	SourceMaterial.BaseColor         = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	SourceMaterial.EmissiveColor     = Maho::FVec3{ 0.1f, 0.2f, 0.3f };
	SourceMaterial.Metallic          = 0.75f;
	SourceMaterial.Roughness         = 0.25f;
	SourceMaterial.bDoubleSided      = true;
	SourceMaterial.bAlphaBlend       = false;
	SourceMaterial.AlbedoTextureGuid = GuidTexture;

	Maho::FStaticMeshAsset SourceMesh = Maho::MakePyramidMeshAsset();
	SourceMesh.DefaultMaterialGuid    = MaterialGuid;

	Maho::FPrefabAsset SourcePrefab;
	SourcePrefab.Name = "BodyPrefab";
	{
		Maho::FPrefabNode Root;
		Root.Name          = "Root";
		Root.ParentIndex   = -1;
		Root.LocalPosition = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Root.LocalScale    = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
		Root.MeshGuid      = MeshGuid;
		SourcePrefab.Nodes.push_back(Root);

		Maho::FPrefabNode Child;
		Child.Name               = "Child";
		Child.ParentIndex        = 0;
		Child.LocalRotationEuler = Maho::FVec3{ 0.1f, 0.2f, 0.3f };
		Child.LocalScale         = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		Child.MeshGuid           = MeshGuid;
		Child.MaterialGuid       = MaterialGuid;
		SourcePrefab.Nodes.push_back(Child);
	}

	const std::filesystem::path TexturePath  = Base / "T_MassetTexture.masset";
	const std::filesystem::path MaterialPath = Base / "M_MassetBody.masset";
	const std::filesystem::path MeshPath     = Base / "SM_MassetBody.masset";
	const std::filesystem::path PrefabPath   = Base / "PF_MassetBody.masset";

	const Maho::FAssetExportHandle TextureExport = Asset->ExportMassetAsync<Maho::FTexture2DAsset>(
		ToUtf8(TexturePath), GuidTexture, {}, SourceTexture);
	const Maho::FAssetExportHandle MaterialExport = Asset->ExportMassetAsync<Maho::FMaterialAsset>(
		ToUtf8(MaterialPath), MaterialGuid, { GuidTexture }, SourceMaterial);
	const Maho::FAssetExportHandle MeshExport = Asset->ExportMassetAsync<Maho::FStaticMeshAsset>(
		ToUtf8(MeshPath), MeshGuid, { MaterialGuid }, SourceMesh);
	const Maho::FAssetExportHandle PrefabExport = Asset->ExportMassetAsync<Maho::FPrefabAsset>(
		ToUtf8(PrefabPath), PrefabGuid, { MeshGuid, MaterialGuid }, SourcePrefab);	Expect(TextureExport.IsValid() && MaterialExport.IsValid() && MeshExport.IsValid()
			&& PrefabExport.IsValid(),
		"Masset: all four ExportMassetAsync<T> writes were queued");

	Asset->WaitForAll();
	Expect(Asset->GetExportState(TextureExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(MaterialExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(MeshExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(PrefabExport) == Maho::EAssetExportState::Succeeded,
		"Masset: every .masset write finished (WaitForAll is the barrier)");
	Expect(std::filesystem::exists(TexturePath, ErrorCode)
			&& std::filesystem::exists(MaterialPath, ErrorCode)
			&& std::filesystem::exists(MeshPath, ErrorCode)
			&& std::filesystem::exists(PrefabPath, ErrorCode),
		"Masset: the four .masset files exist on disk");

	{
		// The texture payload really is the NATIVE layout (12-byte header + raw texels), not a PNG:
		// that is the whole point of a zero-decode load.
		std::ifstream        File(TexturePath, std::ios::binary | std::ios::ate);
		const std::streamoff Size = File.tellg();
		File.seekg(0, std::ios::beg);
		std::vector<std::byte> Bytes(static_cast<std::size_t>((std::max)(std::streamoff{ 0 }, Size)));
		File.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));

		std::span<const std::byte> NativePayload;
		Maho::FMassetHeader        NativeHeader;
		const std::size_t          ExpectedPayload =
			12u + static_cast<std::size_t>(SourceTexture.Width) * SourceTexture.Height * 4u;
		Expect(Maho::IsMassetBytes(Bytes)
				&& Maho::UnpackMassetPayload(Bytes, NativeHeader, NativePayload)
				&& NativeHeader.TypeName == "FTexture2DAsset"
				&& NativePayload.size() == ExpectedPayload,
			"Masset: the texture payload is the NATIVE texel block (12-byte header + raw RGBA8)");
	}

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4u,
		"Masset: ScanContentRoot indexed all four .masset assets (header-only reads)");

	Maho::FAssetRegistryEntry Entry;
	Expect(Asset->FindRegistryEntry(GuidTexture, Entry)
			&& Entry.TypeName == "FTexture2DAsset"
			&& Entry.VirtualPath == "T_MassetTexture.masset"
			&& Entry.Dependencies.empty() && !Entry.PhysicalPath.empty(),
		"Masset: FindRegistryEntry resolved the texture's type / virtual path / (empty) dependencies");
	Expect(Asset->FindRegistryEntry(PrefabGuid, Entry) && Entry.Dependencies.size() == 2u,
		"Masset: the prefab's registry entry carries its two dependency edges");
	Expect(!Asset->FindRegistryEntry(Maho::MakeDeterministicGuid("MassetTest/Missing"), Entry),
		"Masset: an unknown guid is not in the registry");
	Expect(Asset->ListRegistryEntries().size() == 4u
			&& Asset->ListRegistryEntries("FMaterialAsset").size() == 1u
			&& Asset->ListRegistryEntries("FTexture2DAsset").size() == 1u,
		"Masset: ListRegistryEntries returns every entry and filters by exact TypeName");

	// ── 5) Load by GUID: zero text / PNG parsing, every type ─────────────────────────────────────
	const Maho::FAssetHandle TextureHandle = Asset->ImportByGuidAsync<Maho::FTexture2DAsset>(GuidTexture);
	const Maho::FAssetHandle MaterialHandle = Asset->ImportByGuidAsync<Maho::FMaterialAsset>(MaterialGuid);
	const Maho::FAssetHandle MeshHandle = Asset->ImportByGuidAsync<Maho::FStaticMeshAsset>(MeshGuid);
	const Maho::FAssetHandle PrefabHandle = Asset->ImportByGuidAsync<Maho::FPrefabAsset>(PrefabGuid);
	Expect(TextureHandle.IsValid() && MaterialHandle.IsValid() && MeshHandle.IsValid()
			&& PrefabHandle.IsValid(),
		"Masset: ImportByGuidAsync<T> resolved all four identities through the registry");
	Asset->WaitForAll();
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(MaterialHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(PrefabHandle) == Maho::EAssetLoadState::Ready,
		"Masset: all four .masset loads reached Ready");

	{
		const std::shared_ptr<const Maho::FTexture2DAsset> Loaded =
			Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
		Expect(Loaded != nullptr && Loaded->Width == SourceTexture.Width
				&& Loaded->Height == SourceTexture.Height && Loaded->Rgba8 == SourceTexture.Rgba8,
			"Masset: the texture loaded from .masset is PIXEL-IDENTICAL (no PNG decode involved)");
	}
	{
		const std::shared_ptr<const Maho::FMaterialAsset> Loaded =
			Asset->Get<Maho::FMaterialAsset>(MaterialHandle);
		Expect(Loaded != nullptr && Loaded->Name == SourceMaterial.Name
				&& Loaded->BaseColor.X == SourceMaterial.BaseColor.X
				&& Loaded->BaseColor.W == SourceMaterial.BaseColor.W
				&& Loaded->Metallic == SourceMaterial.Metallic
				&& Loaded->Roughness == SourceMaterial.Roughness
				&& Loaded->bDoubleSided == SourceMaterial.bDoubleSided
				&& Loaded->AlbedoTextureGuid == GuidTexture,
			"Masset: FMaterialAsset round-tripped every PBR field and its texture guid");
	}
	{
		const std::shared_ptr<const Maho::FStaticMeshAsset> Loaded =
			Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
		// Every SoA stream must come back byte-exactly -- `Tangents` INCLUDED. That array is the one
		// piece of vertex data the old interleaved payload could not carry at all, so a `.masset` v2
		// round trip that still drops it would be a silent regression rather than a compile error.
		bool bAllStreamsEqual = Loaded != nullptr
			&& Loaded->Positions.size() == SourceMesh.Positions.size()
			&& Loaded->Normals.size() == SourceMesh.Normals.size()
			&& Loaded->Tangents.size() == SourceMesh.Tangents.size()
			&& Loaded->UV0.size() == SourceMesh.UV0.size()
			&& Loaded->Indices == SourceMesh.Indices;
		if (bAllStreamsEqual)
		{
			for (std::size_t Index = 0; Index < SourceMesh.Positions.size(); ++Index)
			{
				const Maho::FVec3& LeftPosition  = Loaded->Positions[Index];
				const Maho::FVec3& RightPosition = SourceMesh.Positions[Index];
				const Maho::FVec3& LeftNormal    = Loaded->Normals[Index];
				const Maho::FVec3& RightNormal   = SourceMesh.Normals[Index];
				const Maho::FVec4& LeftTangent   = Loaded->Tangents[Index];
				const Maho::FVec4& RightTangent  = SourceMesh.Tangents[Index];
				const Maho::FVec2& LeftUv        = Loaded->UV0[Index];
				const Maho::FVec2& RightUv       = SourceMesh.UV0[Index];
				bAllStreamsEqual = bAllStreamsEqual
					&& LeftPosition.X == RightPosition.X && LeftPosition.Y == RightPosition.Y
					&& LeftPosition.Z == RightPosition.Z && LeftNormal.X == RightNormal.X
					&& LeftNormal.Y == RightNormal.Y && LeftNormal.Z == RightNormal.Z
					&& LeftTangent.X == RightTangent.X && LeftTangent.Y == RightTangent.Y
					&& LeftTangent.Z == RightTangent.Z && LeftTangent.W == RightTangent.W
					&& LeftUv.X == RightUv.X && LeftUv.Y == RightUv.Y;
			}
		}
		Expect(Loaded != nullptr && Loaded->BoundsMin.X == SourceMesh.BoundsMin.X
				&& Loaded->BoundsMax.Y == SourceMesh.BoundsMax.Y
				&& Loaded->DefaultMaterialGuid == MaterialGuid,
			"Masset: FStaticMeshAsset round-tripped its AABB and default material guid");
		Expect(bAllStreamsEqual,
			"Masset: the SoA payload round-tripped positions / normals / TANGENTS / uv0 / indices exactly");
		Expect(Loaded != nullptr && !Loaded->Tangents.empty()
				&& Loaded->Tangents.front().W == 1.0f,
			"Masset: the tangent stream survived the container with its handedness w intact");
	}
	{
		// The payload really is the VERSIONED SoA block, not a bare vertex blob: version 2 + five stream
		// counts, and the array runs are strictly in stream order.
		std::ifstream        File(MeshPath, std::ios::binary | std::ios::ate);
		const std::streamoff Size = File.tellg();
		File.seekg(0, std::ios::beg);
		std::vector<std::byte> Bytes(static_cast<std::size_t>((std::max)(std::streamoff{ 0 }, Size)));
		File.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));

		std::span<const std::byte> NativePayload;
		Maho::FMassetHeader        NativeHeader;
		(void)Maho::UnpackMassetPayload(Bytes, NativeHeader, NativePayload);

		Maho::AssetContainerDetail::FByteReader Reader(NativePayload);
		std::uint32_t Version = 0;
		std::uint32_t PositionCount = 0;
		std::uint32_t NormalCount   = 0;
		std::uint32_t TangentCount  = 0;
		std::uint32_t Uv0Count      = 0;
		std::uint32_t IndexCount    = 0;
		const bool bHeaderRead = Reader.ReadU32(Version) && Reader.ReadU32(PositionCount)
			&& Reader.ReadU32(NormalCount) && Reader.ReadU32(TangentCount) && Reader.ReadU32(Uv0Count)
			&& Reader.ReadU32(IndexCount);
		Expect(Maho::IsMassetBytes(Bytes) && NativeHeader.TypeName == "FStaticMeshAsset"
				&& bHeaderRead && Version == 2
				&& PositionCount == SourceMesh.Positions.size()
				&& NormalCount == SourceMesh.Normals.size()
				&& TangentCount == SourceMesh.Tangents.size()
				&& Uv0Count == SourceMesh.UV0.size() && IndexCount == SourceMesh.Indices.size(),
			"Masset: the mesh payload is the VERSIONED SoA block (v2 + one count per stream)");
		Expect(NativePayload.size() == 6u * 4u + 6u * 4u + 16u
				+ PositionCount * 12u + NormalCount * 12u + TangentCount * 16u + Uv0Count * 8u
				+ IndexCount * 4u,
			"Masset: each SoA stream occupies its own contiguous run (12/12/16/8 B per vertex, 4 B indices)");
	}
	{
		const std::shared_ptr<const Maho::FPrefabAsset> Loaded =
			Asset->Get<Maho::FPrefabAsset>(PrefabHandle);
		Expect(Loaded != nullptr && Loaded->Name == SourcePrefab.Name
				&& Loaded->Nodes.size() == 2u && Loaded->Nodes[0].ParentIndex == -1
				&& Loaded->Nodes[1].ParentIndex == 0 && Loaded->Nodes[1].MeshGuid == MeshGuid
				&& Loaded->Nodes[1].LocalScale.X == 0.5f
				&& Loaded->Nodes[1].LocalRotationEuler.Z == SourcePrefab.Nodes[1].LocalRotationEuler.Z,
			"Masset: FPrefabAsset round-tripped the parent indices, transforms and mesh guids");
	}

	// `ReleasePayload` is the renderer's contract: the catalog entry survives, the bulk goes.
	Expect(Asset->ReleasePayload(TextureHandle) && Asset->Get<Maho::FTexture2DAsset>(TextureHandle) == nullptr
			&& Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready,
		"Masset: ReleasePayload dropped the texel block and kept the slot Ready");

	// ── 6) Move the file, re-scan, and load the SAME guid from the NEW path ─────────────────────
	const std::filesystem::path MovedDirectory = Base / "Moved";
	std::filesystem::create_directories(MovedDirectory, ErrorCode);
	const std::filesystem::path MovedTexturePath = MovedDirectory / "T_MassetTexture.masset";
	std::filesystem::rename(TexturePath, MovedTexturePath, ErrorCode);
	Expect(!ErrorCode && std::filesystem::exists(MovedTexturePath, ErrorCode)
			&& !std::filesystem::exists(TexturePath, ErrorCode),
		"Masset: the texture .masset was MOVED into a sub-directory");

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4u,
		"Masset: the re-scan still indexes four assets (the recursive walk followed the move)");
	Maho::FAssetRegistryEntry MovedEntry;
	Expect(Asset->FindRegistryEntry(GuidTexture, MovedEntry)
			&& MovedEntry.PhysicalPath.find("Moved") != std::string::npos,
		"Masset: the registry entry followed the file (same guid, NEW physical path)");

	const Maho::FAssetHandle MovedHandle = Asset->ImportByGuidAsync<Maho::FTexture2DAsset>(GuidTexture);
	Expect(MovedHandle.IsValid() && MovedHandle != TextureHandle,
		"Masset: ImportByGuidAsync allocated a fresh slot for the moved path");
	Asset->WaitForAll();
	{
		const std::shared_ptr<const Maho::FTexture2DAsset> Loaded =
			Asset->Get<Maho::FTexture2DAsset>(MovedHandle);
		Expect(Asset->GetState(MovedHandle) == Maho::EAssetLoadState::Ready && Loaded != nullptr
				&& Loaded->Rgba8 == SourceTexture.Rgba8,
			"Masset: the moved asset still loads pixel-exact through its GUID");
	}

	// ── 7) Teardown: every payload dropped BEFORE the module is unloaded ────────────────────────
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "Masset: Shutdown released every slot and payload");
	Maho::FAssetRegistryEntry AfterShutdown;
	Expect(!Asset->FindRegistryEntry(GuidTexture, AfterShutdown),
		"Masset: the registry is cleared with the service (no stale path survives a reload)");

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Masset: UninstallAll unloaded Asset.dll after every payload was dropped");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Masset: the temporary content root was removed");
}

// ── M4 Step 4.4: `Asset.dll` AS the central resource manager, in a pure-CLI host ────────────────
//
// The Hub, end to end, with NOTHING else installed (no StandardAssets, no Render, no RHI, no ECS):
//   1. two brand-new asset types are published into the RUNTIME codec registry -- so the loader can
//      turn a container's type NAME into a payload without any call site naming a C++ type;
//   2. a 4-container dependency graph plus a 2-container CYCLE is indexed by `ScanContentRoot`;
//   3. three `RequestLoadAsync` packages pull their closures; the cyclic one must TERMINATE;
//   4. a leaf shared by two packages carries `RefCount == 2`, so releasing one package leaves it alive;
//   5. `ReloadAssetAsync` swaps a payload on the SAME handle and announces `Reloaded`;
//   6. two independent cursors read the same lifecycle events (nobody steals anybody's);
//   7. `ReleaseLoadRequest` drops one pin per closure asset, and the last pin unloads automatically.
void TestAssetManagerHub()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 5> Batch{ "Asset", "Log", "Name", "Paths", "Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset"),
		"Hub: InstallBatch installed Asset.dll (scrambled order, no StandardAssets)");
	Expect(Maho::GetStandardAssetCodecs() == nullptr && Maho::GetRenderKit() == nullptr
			&& Maho::GetRHI() == nullptr,
		"Hub: ONLY Asset.dll is installed (pure CPU: no codecs, no render kit, no device)");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Hub: GetAssetService() resolved across the DLL boundary");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Hub: Initialize started the AssetIO thread");

	// ── 1) The runtime codec registry ────────────────────────────────────────────────────────
	Expect(Asset->GetRegisteredAssetTypeCount() == 0,
		"Hub: no codec is registered before a module publishes one");
	Expect(Asset->RegisterAssetType<FHubLeafAsset>(),
		"Hub: RegisterAssetType<FHubLeafAsset>() published a runtime codec");
	Expect(Asset->RegisterAssetType<FHubGroupAsset>(),
		"Hub: RegisterAssetType<FHubGroupAsset>() published a runtime codec");
	Expect(Asset->GetRegisteredAssetTypeCount() == 2,
		"Hub: the codec registry holds exactly the two registered types");
	Expect(!Asset->RegisterAssetType<FHubLeafAsset>(),
		"Hub: a duplicate type name is rejected (the first registration stays authoritative)");
	Expect(!Asset->UnregisterAssetType("FNoSuchAsset"),
		"Hub: unregistering an unknown type reports false instead of touching the table");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "HubTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "HubTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Hub: the temporary HubTest content root exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const Maho::FAssetGuid LeafSharedGuid = Maho::MakeDeterministicGuid("MahoV2/M44/LeafShared");
	const Maho::FAssetGuid LeafOnlyAGuid  = Maho::MakeDeterministicGuid("MahoV2/M44/LeafOnlyA");
	const Maho::FAssetGuid GroupAGuid     = Maho::MakeDeterministicGuid("MahoV2/M44/GroupA");
	const Maho::FAssetGuid GroupBGuid     = Maho::MakeDeterministicGuid("MahoV2/M44/GroupB");
	const Maho::FAssetGuid Cycle1Guid     = Maho::MakeDeterministicGuid("MahoV2/M44/Cycle1");
	const Maho::FAssetGuid Cycle2Guid     = Maho::MakeDeterministicGuid("MahoV2/M44/Cycle2");

	const auto ExportLeaf = [Asset, &ToUtf8](const std::filesystem::path& Path,
		Maho::FAssetGuid Guid, std::vector<Maho::FAssetGuid> Dependencies, std::string Tag,
		std::uint32_t Value)
	{
		FHubLeafAsset Leaf;
		Leaf.Tag   = std::move(Tag);
		Leaf.Value = Value;
		return Asset->ExportMassetAsync<FHubLeafAsset>(ToUtf8(Path), Guid, std::move(Dependencies),
			Leaf);
	};
	const auto ExportGroup = [Asset, &ToUtf8](const std::filesystem::path& Path,
		Maho::FAssetGuid Guid, std::vector<Maho::FAssetGuid> Dependencies, std::string Tag)
	{
		FHubGroupAsset Group;
		Group.Tag = std::move(Tag);
		return Asset->ExportMassetAsync<FHubGroupAsset>(ToUtf8(Path), Guid,
			std::move(Dependencies), Group);
	};

	// GroupA -> { LeafShared, LeafOnlyA }; GroupB -> { LeafShared }; Cycle1 <-> Cycle2.
	const Maho::FAssetExportHandle LeafSharedExport =
		ExportLeaf(Base / "LeafShared.masset", LeafSharedGuid, {}, "LeafShared", 1);
	const Maho::FAssetExportHandle LeafOnlyAExport =
		ExportLeaf(Base / "LeafOnlyA.masset", LeafOnlyAGuid, {}, "LeafOnlyA", 2);
	const Maho::FAssetExportHandle GroupAExport = ExportGroup(Base / "GroupA.masset", GroupAGuid,
		{ LeafSharedGuid, LeafOnlyAGuid }, "GroupA");
	const Maho::FAssetExportHandle GroupBExport =
		ExportGroup(Base / "GroupB.masset", GroupBGuid, { LeafSharedGuid }, "GroupB");
	const Maho::FAssetExportHandle Cycle1Export =
		ExportGroup(Base / "Cycle1.masset", Cycle1Guid, { Cycle2Guid }, "Cycle1");
	const Maho::FAssetExportHandle Cycle2Export =
		ExportGroup(Base / "Cycle2.masset", Cycle2Guid, { Cycle1Guid }, "Cycle2");
	Asset->WaitForAll();
	Expect(LeafSharedExport.IsValid() && LeafOnlyAExport.IsValid() && GroupAExport.IsValid()
			&& GroupBExport.IsValid() && Cycle1Export.IsValid() && Cycle2Export.IsValid()
			&& Asset->GetExportState(LeafSharedExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(Cycle2Export) == Maho::EAssetExportState::Succeeded,
		"Hub: six .masset containers were written (4 graph + a 2-node cycle)");

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 6,
		"Hub: ScanContentRoot indexed all six containers (header-only reads)");

	// ── 2) The dependency closure: three packages, one of them CYCLIC ────────────────────────
	const Maho::FAssetRequestHandle RequestA = Asset->RequestLoadAsync(GroupAGuid);
	const Maho::FAssetRequestHandle RequestB = Asset->RequestLoadAsync(GroupBGuid);
	// The cyclic root: without a `visited` set this call would never return, so reaching the next
	// assertion at all is the anti-hang proof.
	const Maho::FAssetRequestHandle RequestCycle = Asset->RequestLoadAsync(Cycle1Guid);
	Expect(RequestA.IsValid() && RequestB.IsValid() && RequestCycle.IsValid(),
		"Hub: three streaming requests opened (one of them over a CYCLIC dependency graph)");
	Expect(Asset->GetActiveRequestCount() == 3, "Hub: three requests are active");

	Asset->WaitForAll();

	const Maho::FAssetRequestProgress ProgressA = Asset->GetRequestProgress(RequestA);
	Expect(ProgressA.TotalCount == 3 && ProgressA.ReadyCount == 3 && ProgressA.FailedCount == 0,
		"Hub: GroupA's closure is root + 2 leaves (3 assets), all Ready");
	Expect(ProgressA.bComplete && ProgressA.bSucceeded,
		"Hub: GroupA's request reports complete + succeeded");

	const Maho::FAssetRequestProgress ProgressCycle = Asset->GetRequestProgress(RequestCycle);
	Expect(ProgressCycle.TotalCount == 2 && ProgressCycle.ReadyCount == 2
			&& ProgressCycle.FailedCount == 0 && ProgressCycle.bSucceeded,
		"Hub: the CYCLIC closure terminated at 2 assets and succeeded (no infinite walk)");

	std::vector<Maho::FAssetHandle> ClosureA;
	Expect(Asset->GetRequestHandles(RequestA, ClosureA) && ClosureA.size() == 3,
		"Hub: the request exposes the three handles it pinned");

	const Maho::FAssetHandle SharedHandle = Asset->ResolveGuidHandle(LeafSharedGuid);
	const Maho::FAssetHandle OnlyAHandle  = Asset->ResolveGuidHandle(LeafOnlyAGuid);
	const Maho::FAssetHandle GroupAHandle = Asset->ResolveGuidHandle(GroupAGuid);
	const Maho::FAssetHandle GroupBHandle = Asset->ResolveGuidHandle(GroupBGuid);
	Expect(SharedHandle.IsValid() && OnlyAHandle.IsValid() && GroupAHandle.IsValid()
			&& GroupBHandle.IsValid(),
		"Hub: ResolveGuidHandle answers O(1) for every resident identity");

	// The shared leaf is the whole point of reference counting: two packages, two pins, one asset.
	Expect(Asset->GetRefCount(SharedHandle) == 2,
		"Hub: the leaf shared by GroupA and GroupB carries RefCount == 2");
	Expect(Asset->GetRefCount(OnlyAHandle) == 1,
		"Hub: a leaf owned by one package carries RefCount == 1");
	{
		bool bGuidListed = false;
		for (const Maho::FAssetInfo& Info : Asset->ListAssets())
		{
			if (Info.Handle == SharedHandle)
			{
				bGuidListed = Info.Guid == LeafSharedGuid && Info.RefCount == 2;
			}
		}
		Expect(bGuidListed, "Hub: ListAssets reports the stable guid AND the live reference count");
	}

	// ── 3) Hot reload: a payload swap on a STABLE handle ────────────────────────────────────
	//
	// The file is re-exported with the same guid and different bytes, exactly like a re-imported DCC
	// file. Nothing is released: the handle, its generation and its pin count must all survive.
	Expect(ExportLeaf(Base / "LeafOnlyA.masset", LeafOnlyAGuid, {}, "LeafOnlyA-v2", 4242).IsValid(),
		"Hub: LeafOnlyA was re-exported to disk with new content");
	Asset->WaitForAll();
	Expect(Asset->ReloadAssetAsync(OnlyAHandle),
		"Hub: ReloadAssetAsync queued a re-read of the slot's own file");
	Asset->WaitForAll();

	const std::shared_ptr<const FHubLeafAsset> ReloadedPayload = Asset->Get<FHubLeafAsset>(OnlyAHandle);
	Expect(ReloadedPayload != nullptr && ReloadedPayload->Tag == "LeafOnlyA-v2"
			&& ReloadedPayload->Value == 4242,
		"Hub: the hot reload published the NEW payload");
	Expect(Asset->ResolveGuidHandle(LeafOnlyAGuid) == OnlyAHandle,
		"Hub: the handle stayed stable across the reload (guid -> same index/generation)");
	Expect(Asset->GetRefCount(OnlyAHandle) == 1,
		"Hub: the reload did not disturb the reference count");

	// ── 4) The lifecycle ring: two consumers, independent cursors, no stealing ──────────────
	std::uint64_t                           CursorOne = 0;
	std::uint64_t                           CursorTwo = 0;
	std::vector<Maho::FAssetLifecycleEvent> EventsOne;
	std::vector<Maho::FAssetLifecycleEvent> EventsTwo;
	Asset->ReadLifecycleEvents(CursorOne, EventsOne);
	Asset->ReadLifecycleEvents(CursorTwo, EventsTwo);

	Expect(!EventsOne.empty() && EventsOne.size() == EventsTwo.size() && CursorOne == CursorTwo,
		"Hub: two independent cursors read the SAME number of events and end at the same sequence");
	bool bSameSequences = EventsOne.size() == EventsTwo.size();
	for (std::size_t Index = 0; bSameSequences && Index < EventsOne.size(); ++Index)
	{
		bSameSequences = EventsOne[Index].Sequence == EventsTwo[Index].Sequence
			&& EventsOne[Index].Handle == EventsTwo[Index].Handle;
	}
	Expect(bSameSequences, "Hub: the second consumer was NOT robbed of any event");

	bool bSawReloaded = false;
	for (const Maho::FAssetLifecycleEvent& Event : EventsOne)
	{
		if (Event.Type == Maho::EAssetLifecycleEventType::Reloaded && Event.Handle == OnlyAHandle)
		{
			bSawReloaded = Event.Guid == LeafOnlyAGuid && Event.TypeName == "FHubLeafAsset";
		}
	}
	Expect(bSawReloaded,
		"Hub: the reload published a Reloaded event carrying the stable guid and the type name");

	Asset->ReadLifecycleEvents(CursorOne, EventsOne);
	Expect(EventsOne.empty(),
		"Hub: re-reading with an up-to-date cursor yields nothing (a cursor never replays)");

	// ── 5) Releasing a package: shared assets survive, unshared ones unload ─────────────────
	Expect(Asset->ReleaseLoadRequest(RequestA), "Hub: ReleaseLoadRequest(GroupA) succeeded");
	Expect(Asset->GetState(GroupAHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(OnlyAHandle) == Maho::EAssetLoadState::Invalid,
		"Hub: GroupA and its exclusive leaf dropped to RefCount 0 and unloaded automatically");
	Expect(Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetRefCount(SharedHandle) == 1,
		"Hub: the leaf SHARED with GroupB survived with RefCount == 1 (automatic unload is per-asset)");
	Expect(!Asset->ResolveGuidHandle(LeafOnlyAGuid).IsValid(),
		"Hub: the unloaded identity no longer resolves by guid");
	Expect(Asset->GetActiveRequestCount() == 2, "Hub: two requests remain active");

	std::uint64_t                           CursorThree = 0;
	std::vector<Maho::FAssetLifecycleEvent> EventsThree;
	Asset->ReadLifecycleEvents(CursorThree, EventsThree);
	bool bUnloadingOnlyA = false;
	bool bUnloadingShared = false;
	for (const Maho::FAssetLifecycleEvent& Event : EventsThree)
	{
		if (Event.Type != Maho::EAssetLifecycleEventType::Unloading)
		{
			continue;
		}
		bUnloadingOnlyA = bUnloadingOnlyA || Event.Handle == OnlyAHandle;
		bUnloadingShared = bUnloadingShared || Event.Handle == SharedHandle;
	}
	Expect(bUnloadingOnlyA && !bUnloadingShared,
		"Hub: Unloading was published for the unshared assets only (a third cursor sees all of it)");

	// ── 6) Manual pin / unpin on top of the package's pin ───────────────────────────────────
	Expect(Asset->AddRef(SharedHandle) == 2, "Hub: AddRef pinned the shared leaf to 2");
	Expect(Asset->ReleaseRef(SharedHandle) == 1,
		"Hub: ReleaseRef dropped it back to 1 WITHOUT unloading (GroupB still owns a pin)");
	Expect(Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Ready,
		"Hub: the shared leaf is still Ready after the manual pin round trip");

	// ── 7) The last pin unloads, then the cyclic package, then a bogus guid ────────────────
	Expect(Asset->ReleaseLoadRequest(RequestB), "Hub: ReleaseLoadRequest(GroupB) succeeded");
	Expect(Asset->GetState(GroupBHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Invalid,
		"Hub: the LAST pin on the shared leaf unloaded it (and its group) automatically");
	Expect(!Asset->AddRef(SharedHandle) && !Asset->ReleaseRef(SharedHandle)
			&& Asset->GetRefCount(SharedHandle) == 0,
		"Hub: every reference verb answers 0 for a handle that was unloaded");

	Expect(Asset->ReleaseLoadRequest(RequestCycle),
		"Hub: the cyclic package released cleanly (both nodes unloaded)");
	Expect(Asset->GetActiveRequestCount() == 0, "Hub: no request is active any more");
	Expect(!Asset->ReleaseLoadRequest(RequestA),
		"Hub: releasing the same request twice reports false (no double unpin)");

	const Maho::FAssetRequestHandle MissingRequest =
		Asset->RequestLoadAsync(Maho::MakeDeterministicGuid("MahoV2/M44/NotIndexed"));
	Expect(MissingRequest.IsValid(), "Hub: a request for an unindexed guid is accepted, not fatal");
	const Maho::FAssetRequestProgress MissingProgress = Asset->GetRequestProgress(MissingRequest);
	Expect(MissingProgress.TotalCount == 1 && MissingProgress.FailedCount == 1
			&& MissingProgress.ReadyCount == 0 && MissingProgress.bComplete
			&& !MissingProgress.bSucceeded,
		"Hub: an unindexed guid is reported as Failed (complete but NOT succeeded, never a crash)");
	Expect(Asset->ReleaseLoadRequest(MissingRequest), "Hub: the failed request released cleanly");
	Expect(Asset->GetRequestProgress(Maho::FAssetRequestHandle{}).TotalCount == 0,
		"Hub: an invalid request handle reports an empty progress snapshot");

	// ── 8) Teardown: the registry, the ring and the slots all die with the service ──────────
	Expect(Asset->UnregisterAssetType("FHubGroupAsset"),
		"Hub: a module can withdraw its own codec (the reverse of registration)");
	Expect(Asset->GetRegisteredAssetTypeCount() == 1, "Hub: the codec registry shrank to 1");

	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0 && Asset->GetActiveRequestCount() == 0
			&& Asset->GetRegisteredAssetTypeCount() == 0,
		"Hub: Shutdown released every slot, every request and every codec registration");
	{
		std::uint64_t                           CursorAfter = 0;
		std::vector<Maho::FAssetLifecycleEvent> EventsAfter;
		Asset->ReadLifecycleEvents(CursorAfter, EventsAfter);
		Expect(EventsAfter.empty(), "Hub: the lifecycle ring is cleared with the service");
	}

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Hub: UninstallAll unloaded Asset.dll after every payload was dropped");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Hub: the temporary HubTest content root was removed");
}

// ── M4 Step 4.4: `StandardAssets` publishes its 4 types to the Hub and ONE request pulls all 4 ──
//
// This is the downstream-hub link: with `StandardAssets` installed, the four standard container types
// are registered automatically, so a SINGLE `RequestLoadAsync({ PrefabGuid })` walks
// prefab -> mesh -> material -> texture and loads the entire tree. Before Step 4.4 that required four
// hand-written `ImportByGuidAsync<T>` calls whose types only the caller knew.
void TestStandardAssetsHubStreaming()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 6> Batch{ "Asset", "StandardAssets", "Log", "Name", "Paths",
		"Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset")
			&& Modules.IsInstalled("StandardAssets"),
		"HubStandard: Asset.dll + StandardAssets.dll installed from a scrambled order");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr && Maho::GetStandardAssetCodecs() != nullptr,
		"HubStandard: both services resolved across the DLL boundary");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "HubStandard: Initialize started the AssetIO thread");

	Expect(Asset->GetRegisteredAssetTypeCount() == 4,
		"HubStandard: StandardAssets::Startup published exactly its 4 standard codecs to the hub");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "HubStandardTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "HubStandardTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"HubStandard: the temporary content root exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const Maho::FAssetGuid TextureGuid = Maho::MakeDeterministicGuid("MahoV2/M44/T_Hub");
	const Maho::FAssetGuid MaterialGuid = Maho::MakeDeterministicGuid("MahoV2/M44/M_Hub");
	const Maho::FAssetGuid MeshGuid     = Maho::MakeDeterministicGuid("MahoV2/M44/SM_Hub");
	const Maho::FAssetGuid PrefabGuid   = Maho::MakeDeterministicGuid("MahoV2/M44/PF_Hub");

	const Maho::FTexture2DAsset Texture = Maho::MakeCheckerTextureAsset(16, 16, 4);
	Expect(Asset->ExportMassetAsync<Maho::FTexture2DAsset>(ToUtf8(Base / "T_Hub.masset"),
			TextureGuid, {}, Texture).IsValid(),
		"HubStandard: the T_*.masset was queued");

	Maho::FMaterialAsset Material;
	Material.Name               = "M_Hub";
	Material.BaseColor          = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	Material.AlbedoTextureGuid  = TextureGuid;
	Expect(Asset->ExportMassetAsync<Maho::FMaterialAsset>(ToUtf8(Base / "M_Hub.masset"),
			MaterialGuid, { TextureGuid }, Material).IsValid(),
		"HubStandard: the M_*.masset was queued with its texture edge");

	Maho::FStaticMeshAsset Mesh = Maho::MakePyramidMeshAsset();
	Mesh.DefaultMaterialGuid    = MaterialGuid;
	Expect(Asset->ExportMassetAsync<Maho::FStaticMeshAsset>(ToUtf8(Base / "SM_Hub.masset"),
			MeshGuid, { MaterialGuid }, Mesh).IsValid(),
		"HubStandard: the SM_*.masset was queued with its material edge");

	Maho::FPrefabAsset Prefab;
	Prefab.Name = "PF_Hub";
	Maho::FPrefabNode Node;
	Node.Name         = "Body";
	Node.MeshGuid     = MeshGuid;
	Node.MaterialGuid = MaterialGuid;
	Prefab.Nodes.push_back(Node);
	Expect(Asset->ExportMassetAsync<Maho::FPrefabAsset>(ToUtf8(Base / "PF_Hub.masset"),
			PrefabGuid, { MeshGuid, MaterialGuid }, Prefab).IsValid(),
		"HubStandard: the PF_*.masset was queued with its mesh + material edges");
	Asset->WaitForAll();

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4,
		"HubStandard: all four containers were indexed");

	// ONE call, no type names, no per-asset loop: the hub walks the closure itself.
	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(PrefabGuid);
	Expect(Request.IsValid(), "HubStandard: ONE RequestLoadAsync({ PrefabGuid }) opened the package");
	Asset->WaitForAll();

	const Maho::FAssetRequestProgress Progress = Asset->GetRequestProgress(Request);
	Expect(Progress.TotalCount == 4 && Progress.ReadyCount == 4 && Progress.FailedCount == 0,
		"HubStandard: the closure is prefab + mesh + material + texture, all Ready");
	Expect(Progress.bComplete && Progress.bSucceeded,
		"HubStandard: the single request reports complete + succeeded");

	const Maho::FAssetHandle PrefabHandle   = Asset->ResolveGuidHandle(PrefabGuid);
	const Maho::FAssetHandle MeshHandle     = Asset->ResolveGuidHandle(MeshGuid);
	const Maho::FAssetHandle MaterialHandle = Asset->ResolveGuidHandle(MaterialGuid);
	const Maho::FAssetHandle TextureHandle  = Asset->ResolveGuidHandle(TextureGuid);
	Expect(PrefabHandle.IsValid() && MeshHandle.IsValid() && MaterialHandle.IsValid()
			&& TextureHandle.IsValid(),
		"HubStandard: every guid in the closure resolves to a resident slot");

	// ── The decoded payloads, each read in its OWN scope ───────────────────────────────────
	//
	// `Get<T>` hands out a `shared_ptr` whose DELETER was instantiated in `StandardAssets.dll`, so the
	// holder must drop it while that DLL is still mapped (see the unload-order `@warning` in
	// `Asset/IAsset.h`). A function-scope local would be destroyed after `UninstallAll` -- which is a
	// silent `0xC0000005` inside `~shared_ptr`, not a compile error.
	{
		const std::shared_ptr<const Maho::FPrefabAsset> LoadedPrefab =
			Asset->Get<Maho::FPrefabAsset>(PrefabHandle);
		Expect(LoadedPrefab != nullptr && LoadedPrefab->Nodes.size() == 1
				&& LoadedPrefab->Nodes[0].MeshGuid == MeshGuid,
			"HubStandard: the prefab payload decoded and points at the streamed mesh");
	}
	{
		const std::shared_ptr<const Maho::FStaticMeshAsset> LoadedMesh =
			Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
		Expect(LoadedMesh != nullptr && LoadedMesh->IsValid()
				&& LoadedMesh->DefaultMaterialGuid == MaterialGuid,
			"HubStandard: the mesh payload decoded with its material guid");
	}
	{
		const std::shared_ptr<const Maho::FMaterialAsset> LoadedMaterial =
			Asset->Get<Maho::FMaterialAsset>(MaterialHandle);
		Expect(LoadedMaterial != nullptr && LoadedMaterial->AlbedoTextureGuid == TextureGuid,
			"HubStandard: the material payload decoded with its texture guid");
	}
	{
		const std::shared_ptr<const Maho::FTexture2DAsset> LoadedTexture =
			Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
		Expect(LoadedTexture != nullptr && LoadedTexture->IsValid() && LoadedTexture->Width == 16,
			"HubStandard: the texture payload decoded to real RGBA8 texels");
	}
	Expect(Asset->GetRefCount(PrefabHandle) == 1,
		"HubStandard: the closure's pins are owned by the one request");

	Expect(Asset->ReleaseLoadRequest(Request), "HubStandard: the package released cleanly");
	Expect(Asset->GetState(PrefabHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(MaterialHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Invalid,
		"HubStandard: every asset in the closure unloaded automatically with the last pin");

	Asset->Shutdown();
	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"HubStandard: UninstallAll unloaded both DLLs after StandardAssets withdrew its codecs");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"HubStandard: the temporary content root was removed");
}

// ── Step 4.2: the language-agnostic `Script` host + the `LuaScript` backend ────────────────────────
//
// Nothing in this translation unit includes `<lua.h>` or `<sol/sol.hpp>`: the whole VM is driven through
// `IScriptService` / `IScriptLanguage`, which is exactly the property the mechanism exists for. The
// group proves four separate things:
//   1. `InstallBatch` topologically orders `LuaScript -> Script -> Log -> Paths/Config` from a
//      DELIBERATELY reversed list, and the backend then auto-initializes itself on registration;
//   2. every value of the ABI round-trips (`Int64 / Double / String / Bool / Nil`), a syntax error and a
//      runtime error are both reported as `bSucceeded == false` + a non-empty message (never a crash);
//   3. a REAL `.lua` file under a REAL non-ASCII path (`Saved/SandboxTest/书架/test_actor.lua`) is
//      loaded, driven through `CallMethod(self, args...)` (Lua colon semantics), hot-reloaded IN PLACE
//      (same handle runs the new code), and released (the old handle is rejected afterwards);
//   4. the backend is uninstalled and reinstalled at RUNTIME: the service moves its active pointer away
//      (no dangling), degrades gracefully with no backend at all, and replays its cached native
//      bindings into the reinstalled backend -- including one registered while NO backend existed.
void TestScriptAndLuaPlugin()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetScriptService() == nullptr,
		"Script: no IScriptService exists before Script.dll is installed");

	// Reversed on purpose: `LuaScript` is first although it depends on `Script` (which depends on `Log`,
	// which depends on `Paths` + `Config`). Only the topological sort can make this batch work.
	const std::array<std::string_view, 5> Batch{ "LuaScript", "Log", "Config", "Script", "Paths" };
	Expect(Modules.InstallBatch(Batch),
		"Script: InstallBatch installed LuaScript/Script/Log/Config/Paths from a reversed list");
	Expect(Modules.InstalledCount() == 5 && Modules.IsInstalled("Script")
			&& Modules.IsInstalled("LuaScript"),
		"Script: exactly the five batch modules are installed (LuaScript depends on Script)");

	Maho::IScriptService* Script = Maho::GetScriptService();
	Expect(Script != nullptr,
		"Script: GetScriptService() resolved across the DLL boundary without RTTI");
	if (Script == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Script->IsInitialized(), "Script: the host reports initialized");
	Expect(Script->GetLanguageCount() == 1 && Script->GetLanguage("Lua") != nullptr,
		"Script: LuaScript registered the 'Lua' backend while its own module started");
	Expect(Script->GetActiveLanguage() == Script->GetLanguage("Lua"),
		"Script: the only registered backend is the active one");
	Maho::IScriptLanguage* Lua = Script->GetLanguage("Lua");
	Expect(Lua != nullptr && Lua->IsInitialized(),
		"Lua: the backend initialized itself (the host was already initialized)");

	// ── 1) ExecuteString: every value type the ABI carries ─────────────────────────────────────
	const Maho::FScriptCallResult Arith = Script->ExecuteString("return (7 + 5) * 2 - 4", "arith");
	Expect(Arith.bSucceeded && Arith.ReturnValue.Type == Maho::EScriptValueType::Int64
			&& Arith.ReturnValue.AsInt() == 20,
		"Lua: ExecuteString('(7+5)*2-4') returned the Int64 20");

	const Maho::FScriptCallResult Real = Script->ExecuteString("return 3.5 * 2.0", "real");
	Expect(Real.bSucceeded && Real.ReturnValue.Type == Maho::EScriptValueType::Double
			&& NearlyEqual(static_cast<float>(Real.ReturnValue.AsNumber()), 7.0f),
		"Lua: ExecuteString('3.5 * 2.0') returned the Double 7.0");

	const Maho::FScriptCallResult Text = Script->ExecuteString("return 'hello' .. '_' .. 'lua'", "text");
	Expect(Text.bSucceeded && Text.ReturnValue.Type == Maho::EScriptValueType::String
			&& Text.ReturnValue.AsString() == "hello_lua",
		"Lua: ExecuteString concatenation returned the String 'hello_lua'");

	const Maho::FScriptCallResult Truth = Script->ExecuteString("return 5 > 3", "truth");
	Expect(Truth.bSucceeded && Truth.ReturnValue.Type == Maho::EScriptValueType::Bool
			&& Truth.ReturnValue.AsBool(),
		"Lua: ExecuteString('5 > 3') returned the Bool true");

	const Maho::FScriptCallResult Nothing = Script->ExecuteString("return nil", "nothing");
	Expect(Nothing.bSucceeded && Nothing.ReturnValue.IsNil(),
		"Lua: ExecuteString('return nil') returned Nil");
	const Maho::FScriptCallResult NoValue = Script->ExecuteString("local X = 1", "novalue");
	Expect(NoValue.bSucceeded && NoValue.ReturnValue.IsNil(),
		"Lua: a chunk with no return value succeeds with Nil");
	const Maho::FScriptCallResult Table = Script->ExecuteString("return { 1, 2, 3 }", "table");
	Expect(Table.bSucceeded && Table.ReturnValue.IsNil(),
		"Lua: a table is NOT a value in the ABI (tables travel as FScriptHandle modules only)");

	// Errors are VALUES here, not exceptions: syntax, and a runtime `error()`.
	const Maho::FScriptCallResult Syntax = Script->ExecuteString("return (1 + ", "syntax");
	Expect(!Syntax.bSucceeded && !Syntax.ErrorMessage.empty(),
		"Lua: a syntax error is captured (bSucceeded == false + non-empty ErrorMessage)");
	const Maho::FScriptCallResult Runtime = Script->ExecuteString("error('boom')", "runtime");
	Expect(!Runtime.bSucceeded && Runtime.ErrorMessage.find("boom") != std::string::npos,
		"Lua: a runtime error carries Lua's verbatim message ('boom')");

	// ── 2) Native functions: C++ -> Lua -> C++ (all four argument types + every return type) ────
	Expect(Script->RegisterNativeFunction("MathEx", "Add3",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::int64_t Sum = 0;
				for (const Maho::FScriptValue& Value : Args)
				{
					Sum += Value.AsInt();
				}
				return Maho::FScriptValue::MakeInt(Sum);
			}),
		"Script: RegisterNativeFunction('MathEx.Add3') bound a native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Join",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::string Joined;
				for (const Maho::FScriptValue& Value : Args)
				{
					Joined.append(Value.AsString());
				}
				return Maho::FScriptValue::MakeString(Joined);
			}),
		"Script: RegisterNativeFunction('MathEx.Join') bound a string-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Scale",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (Args.size() != 2)
				{
					return Maho::FScriptValue::MakeNil();
				}
				return Maho::FScriptValue::MakeDouble(Args[0].AsNumber() * Args[1].AsNumber());
			}),
		"Script: RegisterNativeFunction('MathEx.Scale') bound a double-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Not",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				return Maho::FScriptValue::MakeBool(Args.empty() ? true : !Args[0].AsBool());
			}),
		"Script: RegisterNativeFunction('MathEx.Not') bound a bool-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Describe",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::string Out;
				for (const Maho::FScriptValue& Value : Args)
				{
					switch (Value.Type)
					{
					case Maho::EScriptValueType::Int64:
						Out += "i=" + std::to_string(Value.IntValue) + ";";
						break;
					case Maho::EScriptValueType::Double:
					{
						char Buffer[64] = {};
						std::snprintf(Buffer, sizeof(Buffer), "d=%.2f;", Value.DoubleValue);
						Out += Buffer;
						break;
					}
					case Maho::EScriptValueType::String:
						Out += "s=" + Value.StringValue + ";";
						break;
					case Maho::EScriptValueType::Bool:
						Out += Value.BoolValue ? "b=true;" : "b=false;";
						break;
					case Maho::EScriptValueType::Nil:
					default:
						Out += "n;";
						break;
					}
				}
				return Maho::FScriptValue::MakeString(Out);
			}),
		"Script: RegisterNativeFunction('MathEx.Describe') bound an all-argument-types native function");
	const auto LogSink = std::make_shared<std::string>();
	Expect(Script->RegisterNativeFunction("Maho", "Log",
			[LogSink](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (!Args.empty())
				{
					*LogSink = Args[0].StringValue;
				}
				return Maho::FScriptValue::MakeNil();
			}),
		"Script: RegisterNativeFunction('Maho.Log') bound a void native function on its own table");
	Expect(Script->GetNativeFunctionCount() == 6,
		"Script: the service cached all six native bindings");

	const Maho::FScriptCallResult Add3 = Script->ExecuteString("return MathEx.Add3(1, 2, 3)", "add3");
	Expect(Add3.bSucceeded && Add3.ReturnValue.AsInt() == 6,
		"Lua: MathEx.Add3(1, 2, 3) crossed C++ -> Lua -> C++ and returned 6");
	const Maho::FScriptCallResult Join = Script->ExecuteString("return MathEx.Join('ab', 'cd')", "join");
	Expect(Join.bSucceeded && Join.ReturnValue.AsString() == "abcd",
		"Lua: MathEx.Join('ab','cd') returned the String 'abcd' (string arguments reach C++)");
	const Maho::FScriptCallResult Scale = Script->ExecuteString("return MathEx.Scale(2.5, 4)", "scale");
	Expect(Scale.bSucceeded && NearlyEqual(static_cast<float>(Scale.ReturnValue.AsNumber()), 10.0f),
		"Lua: MathEx.Scale(2.5, 4) returned the Double 10.0");
	const Maho::FScriptCallResult Not = Script->ExecuteString("return MathEx.Not(true)", "not");
	Expect(Not.bSucceeded && Not.ReturnValue.Type == Maho::EScriptValueType::Bool
			&& !Not.ReturnValue.AsBool(),
		"Lua: MathEx.Not(true) returned the Bool false");
	const Maho::FScriptCallResult Describe =
		Script->ExecuteString("return MathEx.Describe(7, 'x', 1.25, true)", "describe");
	Expect(Describe.bSucceeded && Describe.ReturnValue.AsString() == "i=7;s=x;d=1.25;b=true;",
		"Lua: MathEx.Describe(7,'x',1.25,true) proved every argument type crosses the ABI exactly");
	const Maho::FScriptCallResult Logged = Script->ExecuteString("Maho.Log('hello from lua'); return 1", "log");
	Expect(Logged.bSucceeded && Logged.ReturnValue.AsInt() == 1 && *LogSink == "hello from lua",
		"Lua: a Nil-returning native function (Maho.Log) received the script's string exactly");

	// ── 3) A REAL .lua module under a REAL non-ASCII path ─────────────────────────────────────
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxTest";
	}

	/// The directory name is built from UTF-8 BYTES (`u8string`), never from a narrow ANSI literal:
	/// `path("书架")` would decode those bytes in the ANSI code page and create a mojibake directory,
	/// i.e. it would NOT be the Chinese path this test exists to prove.
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};

	const std::filesystem::path ChineseDir = Base / PathFromUtf8("书架");
	std::filesystem::create_directories(ChineseDir, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(ChineseDir, ErrorCode),
		"Lua: the Chinese-named script directory exists on disk");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const std::filesystem::path ModulePath = ChineseDir / "test_actor.lua";
	const std::string ModulePathUtf8 = ToUtf8(ModulePath);
	Expect(ModulePathUtf8.find("书架") != std::string::npos,
		"Lua: the script path really contains the non-ASCII '书架' segment");

	constexpr const char* KActorV1 = R"LUA(-- MahoV2 Step 4.2 actor script (v1)
local M = {}

M.Name  = "actor"
M.Value = 1
M.Speed = 0

function M:OnInit(Speed)
    self.Speed = Speed
    return self.Value
end

function M:OnUpdate(Dt)
    self.Value = self.Value + self.Speed * Dt
    return self.Value
end

return M
)LUA";

	constexpr const char* KActorV2 = R"LUA(-- MahoV2 Step 4.2 actor script (v2): same shape, new behaviour
local M = {}

M.Name  = "actor_v2"
M.Value = 4242

function M:OnInit(Factor)
    self.Speed = Factor * 10
    return 100
end

function M:OnUpdate(Dt)
    return 4242 + Dt
end

return M
)LUA";

	{
		std::ofstream Out(ModulePath, std::ios::binary | std::ios::trunc);
		Out << KActorV1;
	}
	Expect(std::filesystem::exists(ModulePath, ErrorCode)
			&& std::filesystem::file_size(ModulePath, ErrorCode) > 0,
		"Lua: the v1 script was written into the Chinese-named directory");

	std::string LoadError;
	const Maho::FScriptHandle Actor = Script->LoadModule(ModulePathUtf8, &LoadError);
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[Script] LoadModule error: %s\n", LoadError.c_str());
	}
	Expect(Actor.IsValid(), "Lua: LoadModule read the UTF-8 path and parked the returned table in a slot");
	Expect(Script->GetLoadedModuleCount() == 1, "Lua: exactly one module slot is live");

	const std::array<Maho::FScriptValue, 1> InitArgs{ Maho::FScriptValue::MakeInt(2) };
	const std::array<Maho::FScriptValue, 1> StepArgs{ Maho::FScriptValue::MakeDouble(0.5) };

	const Maho::FScriptCallResult Init = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(Init.bSucceeded && Init.ReturnValue.AsInt() == 1,
		"Lua: CallMethod(OnInit, 2) passed the table as `self` and returned the initial 1");
	const Maho::FScriptCallResult Step = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(Step.bSucceeded && NearlyEqual(static_cast<float>(Step.ReturnValue.AsNumber()), 2.0f),
		"Lua: CallMethod(OnUpdate, 0.5) mutated self.Value through `self`: 1 + 2*0.5 = 2");
	const Maho::FScriptCallResult StepAgain = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(StepAgain.bSucceeded && NearlyEqual(static_cast<float>(StepAgain.ReturnValue.AsNumber()), 3.0f),
		"Lua: the module instance kept its state between calls (3.0 on the second step)");

	// Hot reload IN PLACE: the very same handle must now execute the new file.
	{
		std::ofstream Out(ModulePath, std::ios::binary | std::ios::trunc);
		Out << KActorV2;
	}
	std::string ReloadError;
	Expect(Script->ReloadModule(Actor, ModulePathUtf8, &ReloadError),
		"Lua: ReloadModule re-read the file and replaced the module value in place");
	const Maho::FScriptCallResult ReloadedStep = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(ReloadedStep.bSucceeded
			&& NearlyEqual(static_cast<float>(ReloadedStep.ReturnValue.AsNumber()), 4242.5f),
		"Lua: the SAME FScriptHandle now runs the reloaded logic (4242 + 0.5)");
	const Maho::FScriptCallResult ReloadedInit = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(ReloadedInit.bSucceeded && ReloadedInit.ReturnValue.AsInt() == 100,
		"Lua: the reloaded module's own OnInit returns its new value (100)");

	// A stale generation is rejected by the slot table instead of touching recycled memory.
	Maho::FScriptHandle Stale = Actor;
	Stale.Generation += 1;
	Expect(!Script->CallMethod(Stale, "OnUpdate", StepArgs).bSucceeded,
		"Lua: a handle whose generation does not match the slot is rejected");
	Expect(!Script->ReloadModule(Stale, ModulePathUtf8, &ReloadError),
		"Lua: ReloadModule also rejects the stale handle");

	// A missing file and a broken module must both report through OutError.
	std::string MissingError;
	const Maho::FScriptHandle Missing =
		Script->LoadModule(ToUtf8(ChineseDir / "no_such_actor.lua"), &MissingError);
	Expect(!Missing.IsValid() && !MissingError.empty(),
		"Lua: a missing script file returns an invalid handle plus an error string");
	std::string BrokenError;
	const Maho::FScriptHandle Broken = Script->LoadModuleFromString("return {", "broken", &BrokenError);
	Expect(!Broken.IsValid() && !BrokenError.empty(),
		"Lua: a broken module string returns an invalid handle plus an error string");

	const Maho::FScriptHandle Inline = Script->LoadModuleFromString(
		"local M = {} function M:Hi() return 'hi ' .. self.Who end M.Who = 'inline' return M",
		"inline",
		&BrokenError);
	Expect(Inline.IsValid(), "Lua: LoadModuleFromString loaded an inline module");
	const Maho::FScriptCallResult Hi = Script->CallMethod(Inline, "Hi");
	Expect(Hi.bSucceeded && Hi.ReturnValue.AsString() == "hi inline",
		"Lua: CallMethod with no arguments still passes `self` ('hi inline')");
	Expect(Script->ReleaseModule(Inline), "Lua: ReleaseModule freed the inline module slot");
	Expect(!Script->CallMethod(Inline, "Hi").bSucceeded,
		"Lua: the released inline handle is rejected immediately");

	Expect(Script->ReleaseModule(Actor), "Lua: ReleaseModule freed the actor slot");
	Expect(Script->GetLoadedModuleCount() == 0, "Lua: no module slot is live after the releases");
	Expect(!Script->CallMethod(Actor, "OnUpdate", StepArgs).bSucceeded,
		"Lua: the released actor handle no longer resolves");
	Expect(!Script->ReleaseModule(Actor), "Lua: a second release of the same handle is rejected");

	Script->CollectGarbage();
	Expect(Script->GetLoadedModuleCount() == 0,
		"Lua: a full GC cycle after the releases leaves no live module behind");

	// ── 4) Runtime hot-unplug / hot-replug of the LANGUAGE backend ────────────────────────────
	Expect(Modules.Uninstall("LuaScript"), "LuaScript: the language DLL was uninstalled at runtime");
	Expect(!Modules.IsInstalled("LuaScript"), "LuaScript: the module is gone from the module table");
	Expect(Script->GetLanguageCount() == 0 && Script->GetActiveLanguage() == nullptr,
		"LuaScript: unregistering the ACTIVE backend left no dangling active language");
	const Maho::FScriptCallResult Unplugged = Script->ExecuteString("return 1", "unplugged");
	Expect(!Unplugged.bSucceeded && !Unplugged.ErrorMessage.empty(),
		"LuaScript: with the backend gone the host degrades gracefully (no crash)");
	Expect(Script->GetNativeFunctionCount() == 6,
		"Script: the six native bindings survived the backend unplug (they live in the service)");

	Expect(Modules.Install("LuaScript"), "LuaScript: the language DLL was reinstalled at runtime");
	Expect(Script->GetLanguageCount() == 1 && Script->GetLanguage("Lua") != nullptr,
		"LuaScript: the reinstalled backend registered itself again");
	Expect(Script->GetActiveLanguage() != nullptr && Script->GetActiveLanguage()->IsInitialized(),
		"LuaScript: the reinstalled backend is the active one and rebuilt its VM");
	const Maho::FScriptCallResult Replay = Script->ExecuteString("return MathEx.Add3(20, 22)", "replay");
	Expect(Replay.bSucceeded && Replay.ReturnValue.AsInt() == 42,
		"LuaScript: the cached native bindings were replayed into the reinstalled VM (20+22=42)");
	Expect(Script->ExecuteString("return MathEx.Join('re', 'play')", "replay2").ReturnValue.AsString()
			== "replay",
		"LuaScript: the string-returning binding was replayed too");

	// ── 5) `Script.dll` with NO backend at all: every verb degrades, a binding is cached ──────
	Expect(Modules.Uninstall("LuaScript"), "LuaScript: uninstalled again (the host stays usable)");
	Expect(Modules.Uninstall("Script"), "Script: Script.dll uninstalled at runtime");
	Expect(Maho::GetScriptService() == nullptr,
		"Script: the service disappeared with its DLL (zero link dependency on any consumer)");

	Expect(Modules.Install("Script"), "Script: Script.dll reinstalled WITHOUT any language backend");
	Maho::IScriptService* Bare = Maho::GetScriptService();
	Expect(Bare != nullptr && Bare->IsInitialized(),
		"Script: the host initializes with zero backends");
	Expect(Bare->GetLanguageCount() == 0 && Bare->GetActiveLanguage() == nullptr,
		"Script: there is no language backend in a Script-only process");

	const Maho::FScriptCallResult NoLang = Bare->ExecuteString("return 1", "nolang");
	Expect(!NoLang.bSucceeded && !NoLang.ErrorMessage.empty(),
		"Script: ExecuteString without a backend fails with a message (graceful, no crash)");
	Expect(!Bare->ExecuteFile("missing.lua").bSucceeded,
		"Script: ExecuteFile without a backend fails gracefully");
	Expect(!Bare->LoadModule("missing.lua").IsValid(),
		"Script: LoadModule without a backend returns an invalid handle");
	Expect(!Bare->CallGlobal("Nope").bSucceeded,
		"Script: CallGlobal without a backend fails gracefully");
	Expect(!Bare->CallMethod(Maho::FScriptHandle{}, "Nope").bSucceeded,
		"Script: CallMethod without a backend fails gracefully");
	Expect(!Bare->ReleaseModule(Maho::FScriptHandle{}),
		"Script: ReleaseModule without a backend fails gracefully");
	Expect(Bare->GetLoadedModuleCount() == 0, "Script: no module can be live without a backend");
	Bare->CollectGarbage();
	Expect(true, "Script: CollectGarbage without a backend is a no-op");

	Expect(Bare->RegisterNativeFunction("MathEx", "Triple",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				return Maho::FScriptValue::MakeInt(Args.empty() ? 0 : Args[0].AsInt() * 3);
			}),
		"Script: a native function registered with NO backend is accepted into the cache");
	Expect(Bare->GetNativeFunctionCount() == 1,
		"Script: the cache holds exactly the one binding registered so far");

	// Install the backend ON DEMAND: the binding cached before it existed must be live immediately.
	Expect(Modules.Install("LuaScript"),
		"LuaScript: installed on demand into a Script.dll that is already running");
	const Maho::FScriptCallResult Late = Bare->ExecuteString("return MathEx.Triple(14)", "late");
	Expect(Late.bSucceeded && Late.ReturnValue.AsInt() == 42,
		"Script: the binding cached before the backend existed was replayed and returns 14*3=42");

	Expect(Modules.Uninstall("LuaScript"), "LuaScript: torn down again before the manager is drained");
	Expect(Maho::GetScriptService() != nullptr,
		"Script: the host outlives its backend (uninstalling a language never uninstalls the service)");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetScriptService() == nullptr,
		"Script: UninstallAll unloaded every module and the service is gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Lua: the temporary script directory (with its non-ASCII name) was removed");

	System.Shutdown();
}

// ── B1: a custom `IVFSBackend` owned by THIS module ─────────────────────────────────────────────
//
// The extension point a project-side plugin would use: `VFS.dll` never heard of this type, yet the
// mount table serves its bytes exactly like a physical directory's. Its methods are pure virtuals over
// std types only, so nothing crosses the DLL boundary but a `shared_ptr` the caller owns.
class FVFSProbeBackend final : public Maho::IVFSBackend
{
public:
	FVFSProbeBackend()
	{
		Files.emplace("notes/readme.txt", "probe backend says hello");
		Files.emplace("notes/deep/inner.txt", "nested");
	}

	[[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
	{
		return Maho::EVFSMountType::Custom;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return false; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		return Files.find(std::string(RelativePath)) != Files.end();
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const auto Existing = Files.find(std::string(RelativePath));
		if (Existing == Files.end())
		{
			return false;
		}
		for (const char Character : Existing->second)
		{
			OutBytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::vector<std::byte> Whole;
		if (!ReadFile(RelativePath, Whole) || Offset > Whole.size())
		{
			return false;
		}
		const std::size_t Available = Whole.size() - static_cast<std::size_t>(Offset);
		const std::size_t Wanted    = (MaxBytes < Available) ? MaxBytes : Available;
		OutBytes.assign(Whole.begin() + static_cast<std::ptrdiff_t>(Offset),
			Whole.begin() + static_cast<std::ptrdiff_t>(Offset + Wanted));
		return true;
	}

	bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
	{
		std::string Text;
		for (const std::byte Byte : Bytes)
		{
			Text.push_back(static_cast<char>(static_cast<std::uint8_t>(Byte)));
		}
		Files.insert_or_assign(std::string(RelativePath), std::move(Text));
		return true;
	}

	bool DeleteFile(std::string_view RelativePath) override
	{
		return Files.erase(std::string(RelativePath)) != 0;
	}

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
	{
		const auto Existing = Files.find(std::string(RelativePath));
		if (Existing == Files.end())
		{
			return false;
		}
		OutSize = static_cast<std::uint64_t>(Existing->second.size());
		return true;
	}

	void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const override
	{
		std::string Prefix(RelativeDir);
		if (!Prefix.empty())
		{
			Prefix.push_back('/');
		}
		for (const auto& Pair : Files)
		{
			if (Pair.first.compare(0, Prefix.size(), Prefix) != 0)
			{
				continue;
			}
			const std::string_view Remainder(Pair.first.data() + Prefix.size(),
				Pair.first.size() - Prefix.size());
			if (!bRecursive && Remainder.find('/') != std::string_view::npos)
			{
				continue;
			}
			OutRelativePaths.push_back(Pair.first);
		}
	}

private:
	std::map<std::string, std::string> Files;
};

// ── B1: the virtual file system, and the cross-plugin `.mpak` loop (Asset + LuaScript + Config) ──
void TestVFSPlugin()
{
	// Path / byte helpers. Every filesystem path is built from UTF-8 BYTES (`u8string`), exactly like
	// the engine does, so the Chinese `书架` directory below is the real thing and not mojibake.
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};
	const auto ToBytes = [](std::string_view Text)
	{
		std::vector<std::byte> Bytes(Text.size());
		for (std::size_t Index = 0; Index < Text.size(); ++Index)
		{
			Bytes[Index] = static_cast<std::byte>(static_cast<std::uint8_t>(Text[Index]));
		}
		return Bytes;
	};
	const auto AsText = [](const std::vector<std::byte>& Bytes)
	{
		if (Bytes.empty())
		{
			return std::string{};
		}
		return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
	};
	const auto AsSpan = [](const std::vector<std::byte>& Bytes)
	{
		return std::span<const std::byte>(Bytes.data(), Bytes.size());
	};
	const auto WritePhysical = [](const std::filesystem::path& Path, std::string_view Text)
	{
		std::error_code ErrorCode;
		if (!Path.parent_path().empty())
		{
			std::filesystem::create_directories(Path.parent_path(), ErrorCode);
		}
		std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
		if (!Out.is_open())
		{
			return false;
		}
		Out.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		return Out.good();
	};
	const auto ReadPhysical = [](const std::filesystem::path& Path)
	{
		std::string Text;
		std::ifstream In(Path, std::ios::binary | std::ios::ate);
		if (!In.is_open())
		{
			return Text;
		}
		const std::streamoff Size = In.tellg();
		if (Size <= 0)
		{
			return Text;
		}
		Text.resize(static_cast<std::size_t>(Size));
		In.seekg(0, std::ios::beg);
		In.read(Text.data(), static_cast<std::streamsize>(Size));
		if (In.fail())
		{
			Text.clear();
		}
		return Text;
	};
	const auto ReadPhysicalBytes = [&ReadPhysical, &ToBytes](const std::filesystem::path& Path)
	{
		const std::string Text = ReadPhysical(Path);
		return ToBytes(Text);
	};

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "VFSTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "VFSTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);

	// ═══ 1) Physical mount, INCLUDING a non-ASCII directory ═════════════════════════════════════════
	Expect(Maho::GetVFS() == nullptr,
		"VFS: no IVirtualFileSystem exists before VFS.dll is installed");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference, so the system must outlive the manager (it is drained
	// on every uninstall, i.e. after this function's stack frame is done with it -- at the very end).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	Expect(Modules.Install("VFS"), "VFS: VFS.dll installed as a standalone anonymous plugin");
	Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
	Expect(Vfs != nullptr, "VFS: GetVFS() resolved across the DLL boundary without RTTI");
	if (Vfs == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Vfs->GetMountCount() == 0, "VFS: the mount table of a freshly installed VFS is empty");

	const std::filesystem::path ChineseDir = Base / PathFromUtf8("书架");
	std::filesystem::create_directories(ChineseDir / "Data", ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(ChineseDir, ErrorCode),
		"VFS: the Chinese-named content directory '书架' exists on disk");
	Expect(WritePhysical(ChineseDir / "Data" / "hero.txt", "physical hero"),
		"VFS: a file was written into the Chinese-named directory");

	const std::string ChineseUtf8 = ToUtf8(ChineseDir);
	Expect(ChineseUtf8.find("书架") != std::string::npos,
		"VFS: the mount root really contains the non-ASCII '书架' segment");

	const Maho::FVFSMountHandle Content = Vfs->MountPhysical("/Content", ChineseUtf8, 0, false);
	Expect(Content.IsValid(), "VFS: MountPhysical('/Content', ...书架...) returned a valid handle");
	Expect(Vfs->GetMountCount() == 1, "VFS: exactly one mount point is registered");

	std::vector<std::byte> Bytes;
	std::string            Text;
	Expect(Vfs->Exists("/Content/Data/hero.txt"),
		"VFS: Exists('/Content/Data/hero.txt') resolved through the mount point");
	Expect(Vfs->ReadFile("/Content/Data/hero.txt", Bytes) && AsText(Bytes) == "physical hero",
		"VFS: ReadFile read the Chinese-path file byte for byte");
	Expect(Vfs->ReadTextFile("/Content/Data/hero.txt", Text) && Text == "physical hero",
		"VFS: ReadTextFile read the same file as text");

	Maho::FVFSFileInfo Info;
	Expect(Vfs->GetFileInfo("/Content/Data/hero.txt", Info),
		"VFS: GetFileInfo answered for a physical file");
	Expect(Info.VirtualPath == "/Content/Data/hero.txt" && Info.SizeBytes == 13
			&& Info.SourceType == Maho::EVFSMountType::Physical && Info.Priority == 0 && !Info.bReadOnly,
		"VFS: GetFileInfo reported the canonical path, the size and the Physical source metadata");

	std::vector<Maho::FVFSFileInfo> Listing;
	Vfs->EnumerateFiles("/Content", true, Listing);
	Expect(Listing.size() == 1 && Listing[0].VirtualPath == "/Content/Data/hero.txt",
		"VFS: EnumerateFiles('/Content', recursive) listed exactly the one physical file");

	const std::vector<std::byte> Written = ToBytes("written through the vfs");
	Expect(Vfs->WriteFile("/Content/Data/generated.txt", AsSpan(Written)),
		"VFS: WriteFile created a new file through the virtual path");
	Expect(ReadPhysical(ChineseDir / "Data" / "generated.txt") == "written through the vfs",
		"VFS: the bytes really landed in the PHYSICAL directory (parent dirs created)");
	Expect(Vfs->DeleteFile("/Content/Data/generated.txt"),
		"VFS: DeleteFile removed it through the virtual path");
	Expect(!std::filesystem::exists(ChineseDir / "Data" / "generated.txt", ErrorCode),
		"VFS: the physical file is gone after the virtual delete");

	// ── Path traversal: refused BEFORE any backend sees the path ────────────────────────────────
	Expect(WritePhysical(Base / "secret.txt", "top secret"),
		"VFS: a file OUTSIDE the mount root exists on disk (so the next checks are about the guard)");
	Expect(!Vfs->ReadFile("/Content/../secret.txt", Bytes),
		"VFS: '/Content/../secret.txt' is refused (path traversal via a '..' segment)");
	Expect(!Vfs->Exists("/Content/Data/../Data/hero.txt"),
		"VFS: a '..' in the middle of a virtual path is refused, not normalized away");
	Expect(!Vfs->WriteFile("/Content/../escaped.txt", AsSpan(Written)),
		"VFS: a traversal WRITE is refused");
	Expect(!std::filesystem::exists(Base / "escaped.txt", ErrorCode),
		"VFS: nothing was created outside the mount root by the refused write");
	Expect(!Vfs->DeleteFile("/Content/../secret.txt"),
		"VFS: a traversal DELETE is refused");
	Expect(!Vfs->ReadFile("/Content/Data/./hero.txt", Bytes),
		"VFS: a '.' segment is refused as well");
	Expect(!Vfs->ReadFile("", Bytes) && !Vfs->ReadFile("/", Bytes),
		"VFS: an empty path and the bare root are refused");

	// ═══ 2) Memory mount: no byte ever reaches the disk ════════════════════════════════════════════
	const Maho::FVFSMountHandle Memory = Vfs->MountMemory("/Mem", 0);
	Expect(Memory.IsValid() && Vfs->GetMountCount() == 2,
		"VFS: MountMemory registered a second mount point");

	const std::vector<std::byte> MemoryText = ToBytes("memory hello");
	Expect(Vfs->WriteFile("/Mem/hello.txt", AsSpan(MemoryText)),
		"VFS: a Memory mount accepts a write");
	Expect(!std::filesystem::exists(Base / "Mem" / "hello.txt", ErrorCode),
		"VFS: a Memory mount never creates a file on disk");
	Expect(Vfs->ReadTextFile("/Mem/hello.txt", Text) && Text == "memory hello",
		"VFS: the Memory file reads back unchanged");
	Expect(Vfs->GetFileInfo("/Mem/hello.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Memory && Info.SizeBytes == 12,
		"VFS: GetFileInfo reports the Memory source type and the right size");

	Listing.clear();
	Vfs->EnumerateFiles("/Mem", true, Listing);
	Expect(Listing.size() == 1 && Listing[0].VirtualPath == "/Mem/hello.txt",
		"VFS: EnumerateFiles listed the Memory file");
	Expect(Vfs->DeleteFile("/Mem/hello.txt") && !Vfs->Exists("/Mem/hello.txt"),
		"VFS: DeleteFile removed the Memory file");
	Expect(!Vfs->ReadFile("/Mem/hello.txt", Bytes),
		"VFS: the deleted Memory file can no longer be read");

	// ═══ 3) Priority layering: a Patch mount overrides base content, and unmounting restores it ═════
	const std::filesystem::path BaseLayer  = Base / "BaseLayer";
	const std::filesystem::path PatchLayer = Base / "PatchLayer";
	Expect(WritePhysical(BaseLayer / "hero.txt", "base hero")
			&& WritePhysical(BaseLayer / "only_base.txt", "only in base")
			&& WritePhysical(PatchLayer / "hero.txt", "patch hero"),
		"VFS: the base layer and the patch layer were written to disk");

	const Maho::FVFSMountHandle GameBase = Vfs->MountPhysical("/Game", ToUtf8(BaseLayer), 0, false);
	const Maho::FVFSMountHandle GamePatch = Vfs->MountPhysical("/Game", ToUtf8(PatchLayer), 10, false);
	Expect(GameBase.IsValid() && GamePatch.IsValid(),
		"VFS: two mounts share the '/Game' mount point (base priority 0, patch priority 10)");

	Expect(Vfs->ReadTextFile("/Game/hero.txt", Text) && Text == "patch hero",
		"VFS: the higher-priority mount wins ('patch hero')");
	Expect(Vfs->ReadTextFile("/Game/only_base.txt", Text) && Text == "only in base",
		"VFS: a file only the low-priority mount has is still visible");
	Expect(Vfs->GetFileInfo("/Game/hero.txt", Info) && Info.Priority == 10,
		"VFS: GetFileInfo reports the WINNING mount's priority (10)");

	Listing.clear();
	Vfs->EnumerateFiles("/Game", true, Listing);
	Expect(Listing.size() == 2,
		"VFS: EnumerateFiles de-duplicated '/Game/hero.txt' (base + patch -> ONE entry)");
	{
		bool bFoundWinner = false;
		for (const Maho::FVFSFileInfo& File : Listing)
		{
			if (File.VirtualPath == "/Game/hero.txt")
			{
				bFoundWinner = (File.Priority == 10) && (File.SizeBytes == 10);
			}
		}
		Expect(bFoundWinner,
			"VFS: the surviving entry carries the HIGH-priority metadata (priority 10, size 10)");
	}

	Expect(Vfs->Unmount(GamePatch), "VFS: the patch mount was unmounted at run time");
	Expect(Vfs->ReadTextFile("/Game/hero.txt", Text) && Text == "base hero",
		"VFS: the read FELL BACK to the base layer with no reload");
	Expect(Vfs->GetFileInfo("/Game/hero.txt", Info) && Info.Priority == 0,
		"VFS: GetFileInfo now reports the base layer's priority (0)");
	Expect(!Vfs->Unmount(GamePatch), "VFS: unmounting an already-removed handle reports false");

	// Same priority: the LATER mount wins, and WriteFile lands in the topmost writable layer.
	const Maho::FVFSMountHandle SameFirst  = Vfs->MountMemory("/Same", 0);
	const std::vector<std::byte> FirstText = ToBytes("first");
	Expect(SameFirst.IsValid() && Vfs->WriteFile("/Same/x.txt", AsSpan(FirstText)),
		"VFS: the first '/Same' mount received a file");
	const Maho::FVFSMountHandle SameSecond  = Vfs->MountMemory("/Same", 0);
	const std::vector<std::byte> SecondText = ToBytes("second");
	Expect(SameSecond.IsValid() && Vfs->WriteFile("/Same/x.txt", AsSpan(SecondText)),
		"VFS: a same-priority LATER mount received the write (it is the topmost writable layer)");
	Expect(Vfs->ReadTextFile("/Same/x.txt", Text) && Text == "second",
		"VFS: at equal priority the later mount wins");
	Expect(Vfs->Unmount(SameSecond) && Vfs->ReadTextFile("/Same/x.txt", Text) && Text == "first",
		"VFS: unmounting it falls back to the earlier same-priority mount");
	(void)Vfs->Unmount(SameFirst);

	// ═══ 4) `.mpak`: build, mount, range read, and ONE flipped byte must break the read ════════════
	constexpr const char*        KAlphaPayload = "alpha payload";
	const std::vector<std::byte> AlphaBytes    = ToBytes(KAlphaPayload);
	const std::vector<std::byte> BetaBytes     = ToBytes("binary payload 0123456789");

	std::vector<Maho::FVFSPakEntryInput> PakEntries;
	PakEntries.push_back({ "Data/a.txt", AlphaBytes });
	PakEntries.push_back({ "Data/b.bin", BetaBytes });

	const std::filesystem::path PakPath = Base / "content.mpak";
	const std::string           PakUtf8 = ToUtf8(PakPath);
	Expect(Vfs->BuildPakFile(PakUtf8, std::span<const Maho::FVFSPakEntryInput>(PakEntries.data(),
			PakEntries.size())),
		"VFS: BuildPakFile wrote a real '.mpak' archive");
	Expect(std::filesystem::exists(PakPath, ErrorCode)
			&& std::filesystem::file_size(PakPath, ErrorCode) > 64,
		"VFS: the archive exists on disk and has a header + payload + TOC");

	std::vector<std::byte> PakImage;
	Expect(Vfs->BuildPakBytes(std::span<const Maho::FVFSPakEntryInput>(PakEntries.data(),
			PakEntries.size()), PakImage)
			&& PakImage.size() == std::filesystem::file_size(PakPath, ErrorCode),
		"VFS: BuildPakBytes produced the very same image in memory");

	const Maho::FVFSMountHandle Pak = Vfs->MountPak("/Pak", PakUtf8, 0);
	Expect(Pak.IsValid(), "VFS: MountPak opened and indexed the archive");
	Expect(Vfs->Exists("/Pak/Data/a.txt") && Vfs->Exists("/Pak/Data/b.bin"),
		"VFS: both archived entries are visible through the mount point");
	Expect(Vfs->ReadFile("/Pak/Data/a.txt", Bytes) && AsText(Bytes) == KAlphaPayload,
		"VFS: ReadFile returned the archived payload verbatim");
	Expect(Vfs->GetFileInfo("/Pak/Data/a.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Pak && Info.bReadOnly
			&& Info.SizeBytes == std::string_view(KAlphaPayload).size(),
		"VFS: GetFileInfo reports the Pak source type, its size and that it is read-only");
	Expect(Vfs->ReadFileRange("/Pak/Data/a.txt", 6, 7, Bytes) && AsText(Bytes) == "payload",
		"VFS: ReadFileRange returned exactly [6, 13) of the archived entry");
	Expect(!Vfs->ReadFileRange("/Pak/Data/a.txt", 4096, 16, Bytes),
		"VFS: a range past the end of the entry is refused");
	Expect(!Vfs->WriteFile("/Pak/Data/a.txt", AsSpan(AlphaBytes)),
		"VFS: a Pak mount is read-only, so a write is refused");

	Listing.clear();
	Vfs->EnumerateFiles("/Pak", true, Listing);
	Expect(Listing.size() == 2 && Listing[0].VirtualPath == "/Pak/Data/a.txt"
			&& Listing[1].VirtualPath == "/Pak/Data/b.bin",
		"VFS: EnumerateFiles listed both archived entries in a deterministic order");

	// The SAME archive mounted from BYTES: no file behind it, identical content.
	const Maho::FVFSMountHandle PakMem = Vfs->MountPakFromBytes("/PakMem", PakImage, 0);
	Expect(PakMem.IsValid() && Vfs->ReadFile("/PakMem/Data/a.txt", Bytes)
			&& AsText(Bytes) == KAlphaPayload,
		"VFS: MountPakFromBytes served the same payload out of a memory image");

	// Tamper with ONE payload byte (offset 40 lives inside entry a's payload, which starts at 32).
	{
		std::fstream File(PakPath, std::ios::binary | std::ios::in | std::ios::out);
		Expect(File.is_open(), "VFS: the archive was reopened for the tamper test");
		File.seekg(40, std::ios::beg);
		char Original = 0;
		File.read(&Original, 1);
		File.seekp(40, std::ios::beg);
		const char Flipped = static_cast<char>(static_cast<unsigned char>(Original) ^ 0x5A);
		File.write(&Flipped, 1);
		File.close();
	}
	Expect(Vfs->Unmount(Pak) && Vfs->Unmount(PakMem),
		"VFS: the intact archives were unmounted before re-mounting the tampered one");

	const Maho::FVFSMountHandle Tampered = Vfs->MountPak("/Pak", PakUtf8, 0);
	Expect(Tampered.IsValid(),
		"VFS: the tampered archive still MOUNTS (its header and TOC are intact)");
	Expect(!Vfs->ReadFile("/Pak/Data/a.txt", Bytes),
		"VFS: the tampered entry FAILS its FNV-1a64 integrity check (ReadFile returns false)");
	Expect(!Vfs->ReadFileRange("/Pak/Data/a.txt", 0, 4096, Bytes),
		"VFS: a whole-entry range read of the tampered entry fails too");
	Expect(Vfs->ReadFile("/Pak/Data/b.bin", Bytes) && AsText(Bytes) == "binary payload 0123456789",
		"VFS: the UNTOUCHED entry of the same archive still reads correctly");
	Expect(Vfs->Unmount(Tampered), "VFS: the tampered mount was removed");

	// ═══ 5) A custom `IVFSBackend` supplied by THIS module ═════════════════════════════════════════
	auto                       Probe    = std::make_shared<FVFSProbeBackend>();
	const Maho::FVFSMountHandle Custom  = Vfs->MountBackend("/Custom", std::move(Probe), 0);
	Expect(Custom.IsValid(), "VFS: MountBackend accepted an externally supplied IVFSBackend");
	Expect(Vfs->ReadTextFile("/Custom/notes/readme.txt", Text)
			&& Text == "probe backend says hello",
		"VFS: the custom backend served a file through the mount table");
	Expect(Vfs->GetFileInfo("/Custom/notes/readme.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Custom,
		"VFS: GetFileInfo reports the Custom source type");
	Listing.clear();
	Vfs->EnumerateFiles("/Custom/notes", true, Listing);
	Expect(Listing.size() == 2,
		"VFS: the custom backend's recursive enumeration listed both files");
	const std::vector<std::byte> ProbeText = ToBytes("probe write");
	Expect(Vfs->WriteFile("/Custom/notes/new.txt", AsSpan(ProbeText))
			&& Vfs->ReadTextFile("/Custom/notes/new.txt", Text) && Text == "probe write",
		"VFS: a write through the custom backend round-trips");
	Expect(Vfs->Unmount(Custom) && !Vfs->Exists("/Custom/notes/readme.txt"),
		"VFS: unmounting the custom backend made its files disappear");

	// ═══ 6) Cross-plugin `.mpak` loop: Asset + LuaScript + Config, zero extraction ═════════════════
	const std::array<std::string_view, 7> Stack{ "Asset", "Config", "Log", "LuaScript", "Name", "Paths",
		"Script" };
	Expect(Modules.InstallBatch(Stack),
		"B1: Asset / Config / LuaScript / Script / Log / Name / Paths installed next to VFS");

	Maho::IAssetService*  Asset  = Maho::GetAssetService();
	Maho::IScriptService* Script = Maho::GetScriptService();
	Maho::IConfig*        Config = Maho::GetConfig();
	Expect(Asset != nullptr && Script != nullptr && Config != nullptr,
		"B1: all three consumers resolved their service across the DLL boundary");
	if (Asset == nullptr || Script == nullptr || Config == nullptr)
	{
		Modules.UninstallAll();
		std::filesystem::remove_all(Base, ErrorCode);
		return;
	}
	Expect(Asset->Initialize(), "B1: the AssetIO thread started");
	Expect(Asset->RegisterAssetType<FHubGroupAsset>() && Asset->RegisterAssetType<FHubLeafAsset>(),
		"B1: the two test codecs were published into the runtime registry");

	// The `.masset` tree is produced by the REAL exporter into a scratch directory first, so the bytes
	// that go into the archive are genuine engine containers (header + guid + type name + edges).
	const Maho::FAssetGuid LeafAGuid = Maho::MakeDeterministicGuid("MahoV2/B1/LeafA");
	const Maho::FAssetGuid LeafBGuid = Maho::MakeDeterministicGuid("MahoV2/B1/LeafB");
	const Maho::FAssetGuid GroupGuid = Maho::MakeDeterministicGuid("MahoV2/B1/Group");

	const std::filesystem::path BundleSource = Base / "BundleSource";
	std::filesystem::create_directories(BundleSource, ErrorCode);
	const auto ExportLeaf = [Asset, &ToUtf8](const std::filesystem::path& Path, Maho::FAssetGuid Guid,
		Maho::FAssetGuid Dependency, std::string Tag, std::uint32_t Value)
	{
		FHubLeafAsset Leaf;
		Leaf.Tag   = std::move(Tag);
		Leaf.Value = Value;
		return Asset->ExportMassetAsync<FHubLeafAsset>(ToUtf8(Path), Guid,
			Dependency.IsValid() ? std::vector<Maho::FAssetGuid>{ Dependency }
								 : std::vector<Maho::FAssetGuid>{},
			Leaf);
	};
	const auto ExportGroup = [Asset, &ToUtf8](const std::filesystem::path& Path, Maho::FAssetGuid Guid,
		std::vector<Maho::FAssetGuid> Dependencies, std::string Tag)
	{
		FHubGroupAsset Group;
		Group.Tag = std::move(Tag);
		return Asset->ExportMassetAsync<FHubGroupAsset>(ToUtf8(Path), Guid, std::move(Dependencies),
			Group);
	};

	const Maho::FAssetExportHandle LeafAExport = ExportLeaf(BundleSource / "LeafA.masset", LeafAGuid,
		{}, "LeafA", 11);
	const Maho::FAssetExportHandle LeafBExport = ExportLeaf(BundleSource / "LeafB.masset", LeafBGuid,
		LeafAGuid, "LeafB", 22); // LeafB -> LeafA: a two-level tree, not a flat list
	const Maho::FAssetExportHandle GroupExport = ExportGroup(BundleSource / "Group.masset", GroupGuid,
		{ LeafAGuid, LeafBGuid }, "Group");
	Asset->WaitForAll();
	Expect(LeafAExport.IsValid() && LeafBExport.IsValid() && GroupExport.IsValid()
			&& Asset->GetExportState(LeafAExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(LeafBExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(GroupExport) == Maho::EAssetExportState::Succeeded,
		"B1: a Group -> { LeafA, LeafB } -> LeafA .masset tree was exported");

	constexpr std::string_view KBundleScript = R"LUA(-- MahoV2 B1: executed straight out of a .mpak
local Actor = {}

Actor.Value = 0

function Actor:OnInit(Start)
    self.Value = Start
    return self.Value
end

function Actor:OnUpdate(Dt)
    self.Value = self.Value + Dt
    return self.Value
end

return Actor
)LUA";

	constexpr std::string_view KBundleIni = R"INI([Game]
Name=MahoV2 Bundle
Lives=3
[Spawn]
Prefab=/Bundle/Assets/Group.masset
)INI";

	std::vector<Maho::FVFSPakEntryInput> BundleEntries;
	BundleEntries.push_back({ "Assets/Group.masset", ReadPhysicalBytes(BundleSource / "Group.masset") });
	BundleEntries.push_back({ "Assets/LeafA.masset", ReadPhysicalBytes(BundleSource / "LeafA.masset") });
	BundleEntries.push_back({ "Assets/LeafB.masset", ReadPhysicalBytes(BundleSource / "LeafB.masset") });
	BundleEntries.push_back({ "Scripts/actor.lua", ToBytes(KBundleScript) });
	BundleEntries.push_back({ "Config/game.ini", ToBytes(KBundleIni) });

	const std::filesystem::path BundlePakPath = Base / "bundle.mpak";
	const std::string           BundlePakUtf8 = ToUtf8(BundlePakPath);
	Expect(Vfs->BuildPakFile(BundlePakUtf8, std::span<const Maho::FVFSPakEntryInput>(
			BundleEntries.data(), BundleEntries.size())),
		"B1: ONE '.mpak' now carries the .masset tree + the .lua script + the .ini config");

	const Maho::FVFSMountHandle Bundle = Vfs->MountPak("/Bundle", BundlePakUtf8, 100);
	Expect(Bundle.IsValid(), "B1: the bundle archive was mounted at '/Bundle'");

	// ── Asset: index the archive and load the whole dependency tree BY GUID ──────────────────────
	Expect(Asset->ScanContentRoot("/Bundle/Assets") == 3,
		"B1: Asset->ScanContentRoot indexed all three .masset headers through VFS range reads");
	const std::vector<Maho::FAssetRegistryEntry> Indexed = Asset->ListRegistryEntries("FHubLeafAsset");
	Expect(Indexed.size() == 2,
		"B1: the registry holds the two indexed leaf assets by their runtime type name");

	Maho::FAssetRegistryEntry GroupEntry;
	Expect(Asset->FindRegistryEntry(GroupGuid, GroupEntry),
		"B1: the group guid is in the registry");
	Expect(GroupEntry.PhysicalPath == "/Bundle/Assets/Group.masset"
			&& GroupEntry.VirtualPath == "Group.masset",
		"B1: the registry points the guid at the IN-ARCHIVE virtual path (nothing was extracted)");
	Expect(GroupEntry.Dependencies.size() == 2,
		"B1: the dependency edges came out of the .mpak's container header");

	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(GroupGuid);
	Expect(Request.IsValid(), "B1: RequestLoadAsync opened a streaming request for the group guid");
	Asset->WaitForAll();
	const Maho::FAssetRequestProgress Progress = Asset->GetRequestProgress(Request);
	Expect(Progress.TotalCount == 3 && Progress.ReadyCount == 3 && Progress.FailedCount == 0
			&& Progress.bComplete && Progress.bSucceeded,
		"B1: the ENTIRE dependency tree loaded out of the .mpak (3 assets, all Ready)");

	const Maho::FAssetHandle GroupHandle = Asset->ResolveGuidHandle(GroupGuid);
	const std::shared_ptr<const FHubGroupAsset> GroupPayload = Asset->Get<FHubGroupAsset>(GroupHandle);
	Expect(GroupPayload != nullptr && GroupPayload->Tag == "Group",
		"B1: the group payload decoded correctly after travelling through the archive");
	const Maho::FAssetHandle LeafAHandle = Asset->ResolveGuidHandle(LeafAGuid);
	const std::shared_ptr<const FHubLeafAsset> LeafAPayload = Asset->Get<FHubLeafAsset>(LeafAHandle);
	Expect(LeafAPayload != nullptr && LeafAPayload->Tag == "LeafA" && LeafAPayload->Value == 11,
		"B1: a transitive dependency's payload decoded with its own field values intact");

	// ── LuaScript: execute a module straight out of the same archive ─────────────────────────────
	std::string ScriptError;
	const Maho::FScriptHandle Actor = Script->LoadModule("/Bundle/Scripts/actor.lua", &ScriptError);
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[B1] LoadModule from the .mpak failed: %s\n", ScriptError.c_str());
	}
	Expect(Actor.IsValid(), "B1: LuaScript->LoadModule read the script straight out of the .mpak");
	const std::array<Maho::FScriptValue, 1> InitArgs{ Maho::FScriptValue::MakeInt(7) };
	const std::array<Maho::FScriptValue, 1> StepArgs{ Maho::FScriptValue::MakeDouble(0.5) };
	const Maho::FScriptCallResult           Init = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(Init.bSucceeded && Init.ReturnValue.AsInt() == 7,
		"B1: the archived script RAN (CallMethod(OnInit, 7) returned 7)");
	const Maho::FScriptCallResult Step = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(Step.bSucceeded && NearlyEqual(static_cast<float>(Step.ReturnValue.AsNumber()), 7.5f),
		"B1: the archived script kept its state between calls (7 + 0.5)");
	Expect(Script->ReleaseModule(Actor), "B1: the archived module's slot was released");

	// ── Config: parse an INI straight out of the same archive ─────────────────────────────────────
	const std::filesystem::path VirtualIni(PathFromUtf8("/Bundle/Config/game.ini"));
	Expect(Config->LoadFile(VirtualIni),
		"B1: Config->LoadFile read the INI straight out of the .mpak");
	Expect(Config->GetString("Game", "Name", "") == "MahoV2 Bundle",
		"B1: the archived INI's string value parsed correctly");
	Expect(Config->GetInt("Game", "Lives", 0) == 3,
		"B1: the archived INI's integer value parsed correctly");
	Expect(Config->GetString("Spawn", "Prefab", "") == "/Bundle/Assets/Group.masset",
		"B1: a virtual path can be stored in the INI and read back verbatim");

	// ── Backward compatibility: the PHYSICAL path behaviour is untouched ─────────────────────────
	const std::filesystem::path PhysicalIni = BundleSource / "physical.ini";
	Expect(WritePhysical(PhysicalIni, "[Game]\nName=Physical\n"),
		"B1: a physical INI file was written next to the bundle sources");
	Expect(Config->LoadFile(PhysicalIni) && Config->GetString("Game", "Name", "") == "Physical",
		"B1: a plain PHYSICAL INI still loads through the legacy path (100% backward compatible)");
	Expect(Asset->GetAssetCount() == 3,
		"B1: exactly the three archived assets are resident (no duplicate slot from the physical export)");

	// ── Teardown: drain, release, unmount, then unload everything ────────────────────────────────
	Expect(Asset->ReleaseLoadRequest(Request), "B1: the streaming request was released");
	Script->CollectGarbage();
	Asset->WaitForAll();
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "B1: every payload was released with the service");

	Expect(Vfs->Unmount(Bundle), "B1: the bundle archive was unmounted");
	Expect(!Vfs->Exists("/Bundle/Assets/Group.masset"),
		"B1: nothing under the unmounted archive resolves any more");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetVFS() == nullptr,
		"VFS: UninstallAll unloaded every module and the VFS service is gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"VFS: the temporary content tree (including the Chinese-named directory) was removed");

	System.Shutdown();
}

// ═══ B2: the reflection table (`Reflect.dll`) + the two-backend serializer (`Archive.dll`) ═══════
//
// Nothing below includes a code generator, a macro or a third-party JSON library: a type is described
// ONCE with `Maho::TReflectTypeBuilder<T>` and then written / read by `Archive` in either backend. The
// group proves seven separate things:
//   1. every `EReflectFieldType` round-trips EXACTLY (bit-exact floats, 64-bit ints, guid halves) in
//      BOTH formats, and the JSON document is genuinely readable (indented, `$type` / `$version`,
//      enum by name, guid as 32 hex characters);
//   2. `bTransient` fields are never written and never overwritten;
//   3. schema evolution works in both directions and in both formats: a retired field is skipped, an
//      added field keeps its C++ default, and REORDERED fields are restored exactly;
//   4. malformed input (wrong magic, truncated stream, broken JSON, wrong value type, unregistered
//      type, empty input) is a `false` + a message, never a crash;
//   5. the registry answers concurrent readers with value copies while a writer churns the table;
//   6. `StandardAssets` publishes `FMaterialAsset` / `FPrefabNode` / `FPrefabAsset` at startup and
//      withdraws them at shutdown (and `GameWorld` does the same for its two components);
//   7. a project type serialized by `StandardAssets`' own `ArrayOps` goes THROUGH the VFS memory
//      mount as JSON and comes back field-for-field identical.
enum class EReflectProbeColor : std::uint8_t
{
	Red   = 0,
	Green = 1,
	Blue  = 2,
};

/// @brief A nested, deliberately NON-trivially-copyable struct (it owns a `std::string`), so a `Struct`
///        field can only round-trip if the codec really recurses instead of `memcpy`-ing bytes.
struct FReflectProbeNested
{
	std::int32_t Label  = 0;
	float        Weight = 0.0f;
	std::string  Tag;
};

/// @brief One struct covering EVERY `EReflectFieldType`, plus one `bTransient` field.
struct FReflectProbeAll
{
	bool                            bFlag = false;
	std::int32_t                    I32   = 0;
	std::uint32_t                   U32   = 0;
	std::int64_t                    I64   = 0;
	std::uint64_t                   U64   = 0;
	float                           F32   = 0.0f;
	double                          F64   = 0.0;
	std::string                     Text;
	Maho::FVec2                     V2{};
	Maho::FVec3                     V3{};
	Maho::FVec4                     V4{};
	Maho::FAssetGuid                Guid{};
	EReflectProbeColor              Color = EReflectProbeColor::Red;
	FReflectProbeNested             Nested;
	std::vector<std::int32_t>       Numbers;
	std::vector<FReflectProbeNested> Items;
	float                           TransientValue = 0.0f; ///< `bTransient`: never serialized
};

/// @brief The V1 shape of an evolving type: it still has `OldRemoved`, and `A` precedes `B`.
struct FReflectEvoV1
{
	std::int32_t A          = 0;
	std::int32_t B          = 0;
	std::int32_t OldRemoved = 0;
};

/// @brief The V2 shape: `OldRemoved` is gone, `NewAdded` arrives with a default, and `B` now precedes `A`.
struct FReflectEvoV2
{
	std::int32_t B        = 0;
	std::int32_t A        = 0;
	std::int32_t NewAdded = 42;
};

/// @brief A throw-away type for the concurrent-reader stress (registered / unregistered in a loop).
struct FReflectScratch
{
	std::int32_t Value = 0;
};

/// @brief The B5 transaction probe: a small REFLECTED struct the undo/redo test edits field by field.
///
/// It is deliberately non-trivially-copyable (`std::string Label`), so restoring a snapshot can only
/// work through `Archive`'s field-name codec -- a `memcpy` of the object would duplicate the string's
/// heap pointer and double-free on the next restore.
struct FTransactionProbe
{
	Maho::FVec3 Position{};
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };
	float       Speed = 0.0f;
	std::string Label;
};

/// @brief Publishes the probe types (offset measurement, type deduction and ArrayOps, all header-only).
void RegisterProbeTypes(Maho::IReflectRegistry& Reflect)
{
	Maho::TReflectTypeBuilder<FReflectProbeNested>("FReflectProbeNested", 1)
		.Field("Label", &FReflectProbeNested::Label)
		.Field("Weight", &FReflectProbeNested::Weight)
		.Field("Tag", &FReflectProbeNested::Tag)
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectProbeAll>("FReflectProbeAll", 1)
		.Field("bFlag", &FReflectProbeAll::bFlag)
		.Field("I32", &FReflectProbeAll::I32)
		.Field("U32", &FReflectProbeAll::U32)
		.Field("I64", &FReflectProbeAll::I64)
		.Field("U64", &FReflectProbeAll::U64)
		.Field("F32", &FReflectProbeAll::F32)
		.Field("F64", &FReflectProbeAll::F64)
		.Field("Text", &FReflectProbeAll::Text)
		.FieldVec2("V2", &FReflectProbeAll::V2)
		.FieldVec3("V3", &FReflectProbeAll::V3)
		.FieldVec4("V4", &FReflectProbeAll::V4)
		.FieldGuid("Guid", &FReflectProbeAll::Guid)
		.FieldEnum("Color", &FReflectProbeAll::Color, { { "Red", 0 }, { "Green", 1 }, { "Blue", 2 } })
		.FieldStruct("Nested", &FReflectProbeAll::Nested)
		.FieldArray("Numbers", &FReflectProbeAll::Numbers)
		.FieldArray("Items", &FReflectProbeAll::Items)
		.Field("TransientValue", &FReflectProbeAll::TransientValue, { .bTransient = true })
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectEvoV1>("FReflectEvo", 1)
		.Field("A", &FReflectEvoV1::A)
		.Field("B", &FReflectEvoV1::B)
		.Field("OldRemoved", &FReflectEvoV1::OldRemoved)
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectEvoV2>("FReflectEvoV2", 2)
		.Field("B", &FReflectEvoV2::B)
		.Field("A", &FReflectEvoV2::A)
		.Field("NewAdded", &FReflectEvoV2::NewAdded)
		.Register(Reflect);
}

/// @brief Field-for-field equality of `FReflectProbeAll` (the `bTransient` field is excluded on purpose).
bool SameProbe(const FReflectProbeAll& Left, const FReflectProbeAll& Right)
{
	if (Left.bFlag != Right.bFlag || Left.I32 != Right.I32 || Left.U32 != Right.U32
		|| Left.I64 != Right.I64 || Left.U64 != Right.U64 || Left.F32 != Right.F32
		|| Left.F64 != Right.F64 || Left.Text != Right.Text || Left.V2.X != Right.V2.X
		|| Left.V2.Y != Right.V2.Y || Left.V3.X != Right.V3.X || Left.V3.Y != Right.V3.Y
		|| Left.V3.Z != Right.V3.Z || Left.V4.X != Right.V4.X || Left.V4.Y != Right.V4.Y
		|| Left.V4.Z != Right.V4.Z || Left.V4.W != Right.V4.W
		|| Left.Guid.High != Right.Guid.High || Left.Guid.Low != Right.Guid.Low
		|| Left.Color != Right.Color || Left.Nested.Label != Right.Nested.Label
		|| Left.Nested.Weight != Right.Nested.Weight || Left.Nested.Tag != Right.Nested.Tag
		|| Left.Numbers != Right.Numbers || Left.Items.size() != Right.Items.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.Items.size(); ++Index)
	{
		if (Left.Items[Index].Label != Right.Items[Index].Label
			|| Left.Items[Index].Weight != Right.Items[Index].Weight
			|| Left.Items[Index].Tag != Right.Items[Index].Tag)
		{
			return false;
		}
	}
	return true;
}

void TestReflectAndArchivePlugin()
{
	// ── 0) Neither service exists before the plugins are installed ───────────────────────────────
	Expect(Maho::GetReflectRegistry() == nullptr && Maho::GetArchiveService() == nullptr,
		"B2: no reflection registry / archive service exists before installation");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference: it must outlive the manager (see the B1 post-mortem).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	// Deliberately scrambled: `Archive` before `Reflect`, `StandardAssets` / `GameWorld` before both.
	// `InstallBatch`'s topological sort is what makes the project-side registrations possible WITHOUT a
	// hard module dependency: Reflect depends only on Log, Asset depends on Paths+Name+Log, and
	// StandardAssets depends on Asset+Log -- so Reflect is ALWAYS started before StandardAssets even
	// though StandardAssets does not declare it.
	const std::array<std::string_view, 11> Batch{ "StandardAssets", "Archive", "GameWorld", "VFS",
		"Asset", "ECS", "Reflect", "Config", "Name", "Log", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Reflect")
			&& Modules.IsInstalled("Archive") && Modules.IsInstalled("StandardAssets"),
		"B2: Reflect.dll + Archive.dll + StandardAssets.dll installed from a scrambled batch (sorted)");

	Maho::IReflectRegistry*    Reflect = Maho::GetReflectRegistry();
	Maho::IArchiveService*     Archive = Maho::GetArchiveService();
	Maho::IVirtualFileSystem*  Vfs     = Maho::GetVFS();
	Expect(Reflect != nullptr && Archive != nullptr && Vfs != nullptr,
		"B2: IReflectRegistry / IArchiveService / IVirtualFileSystem all resolved anonymously");
	if (Reflect == nullptr || Archive == nullptr || Vfs == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	// ── 1) StandardAssets registered its three types at startup ──────────────────────────────────
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FMaterialAsset>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FPrefabNode>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FPrefabAsset>()),
		"B2: StandardAssets::Startup registered FMaterialAsset / FPrefabNode / FPrefabAsset");
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FTransformComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FVelocityComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FMeshRenderComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FCameraComponent>()),
		"B2: GameWorld::Startup registered all four standard components");
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FSceneEntityRecord>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FSceneDocument>()),
		"M1: GameWorld::Startup registered the .mscene document + record types");

	const std::size_t ProjectTypeCount = Reflect->GetTypeCount();
	Expect(ProjectTypeCount == 9,
		"B2/M1: the two project plugins published exactly nine types (3 assets + 4 components + 2 scene)");

	Maho::FReflectTypeDesc MaterialDesc;
	Expect(Reflect->GetTypeDescByName("FMaterialAsset", MaterialDesc)
			&& MaterialDesc.Fields.size() == 10 && MaterialDesc.SchemaVersion == 1
			&& MaterialDesc.Size == sizeof(Maho::FMaterialAsset),
		"B2: 'FMaterialAsset' is present by NAME with its ten fields and its schema version");

	Maho::FReflectTypeDesc PrefabDesc;
	const Maho::FReflectFieldDesc* NodesField = nullptr;
	if (Reflect->GetTypeDescByName("FPrefabAsset", PrefabDesc))
	{
		NodesField = PrefabDesc.FindField("Nodes");
	}
	Expect(NodesField != nullptr
			&& NodesField->FieldType == Maho::EReflectFieldType::Array
			&& NodesField->ElementType == Maho::EReflectFieldType::Struct
			&& NodesField->SubTypeId == Maho::TypeToken<Maho::FPrefabNode>()
			&& NodesField->ArrayOps.GetElementConst != nullptr,
		"B2: FPrefabAsset::Nodes is a reflected ARRAY of the reflected struct FPrefabNode");

	// ── 2) The builder measures offsets instead of assuming them ────────────────────────────────
	RegisterProbeTypes(*Reflect);
	Expect(Reflect->GetTypeCount() == ProjectTypeCount + 4,
		"B2: the four probe types were published");

	Maho::FReflectTypeDesc AllDesc;
	Expect(Reflect->GetTypeDesc(Maho::TypeToken<FReflectProbeAll>(), AllDesc)
			&& AllDesc.Fields.size() == 17 && AllDesc.Size == sizeof(FReflectProbeAll),
		"B2: 'FReflectProbeAll' carries all 17 declared fields");
	{
		FReflectProbeAll Probe;
		const auto OffsetOf = [&Probe](const void* Member)
		{
			return static_cast<std::size_t>(
				static_cast<const std::byte*>(Member) - reinterpret_cast<const std::byte*>(&Probe));
		};
		const Maho::FReflectFieldDesc* TextField  = AllDesc.FindField("Text");
		const Maho::FReflectFieldDesc* GuidField  = AllDesc.FindField("Guid");
		const Maho::FReflectFieldDesc* ItemsField = AllDesc.FindField("Items");
		Expect(TextField != nullptr && TextField->Offset == OffsetOf(&Probe.Text)
				&& GuidField != nullptr && GuidField->Offset == OffsetOf(&Probe.Guid)
				&& ItemsField != nullptr && ItemsField->Offset == OffsetOf(&Probe.Items),
			"B2: offsets are measured on a real instance (non-standard-layout structs included)");
		Expect(TextField != nullptr && TextField->FieldType == Maho::EReflectFieldType::String
				&& GuidField != nullptr && GuidField->FieldType == Maho::EReflectFieldType::Guid
				&& ItemsField != nullptr && ItemsField->FieldType == Maho::EReflectFieldType::Array,
			"B2: the builder deduced String / Guid / Array from the member pointers");
	}

	// ── 3) Registry semantics: value copies, name lookup, collisions, unknown ids ───────────────
	{
		const std::vector<Maho::FReflectTypeDesc> All = Reflect->ListTypes();
		Expect(All.size() == Reflect->GetTypeCount(),
			"B2: ListTypes returns one value-copied descriptor per registered type");
		const Maho::FReflectTypeDesc Snapshot = All.back();
		Expect(Reflect->GetTypeDescByName(Snapshot.TypeName, AllDesc)
				&& AllDesc.TypeName == Snapshot.TypeName,
			"B2: GetTypeDescByName round-trips a name taken from ListTypes");
		Expect(!Reflect->GetTypeDescByName("FNoSuchType", AllDesc)
				&& AllDesc.TypeName == Snapshot.TypeName,
			"B2: an unknown name answers false and leaves the caller's snapshot untouched");
		Expect(!Reflect->GetTypeDescByName("", AllDesc),
			"B2: an empty name is rejected instead of matching the first entry");

		Maho::FReflectTypeDesc Empty;
		Expect(!Reflect->GetTypeDesc(nullptr, Empty) && !Reflect->HasType(nullptr),
			"B2: a null TypeId answers false / not-found");
		Expect(!Reflect->RegisterType(Maho::FReflectTypeDesc{}),
			"B2: a descriptor with no id / name / size is rejected");
		Expect(!Reflect->UnregisterType(Maho::TypeToken<double>()),
			"B2: unregistering a type that was never registered answers false");

		Maho::TReflectTypeBuilder<FReflectProbeNested> Duplicate("FReflectProbeNested", 1);
		Duplicate.Field("Label", &FReflectProbeNested::Label);
		Expect(!Duplicate.Register(*Reflect),
			"B2: a duplicate TypeName is refused (the table never holds two 'FReflectProbeNested')");
	}

	// ── 4) EVERY field type round-trips, in BOTH backends ───────────────────────────────────────
	const auto ToBytes = [](std::string_view Text)
	{
		std::vector<std::byte> Bytes(Text.size());
		for (std::size_t Index = 0; Index < Text.size(); ++Index)
		{
			Bytes[Index] = static_cast<std::byte>(static_cast<std::uint8_t>(Text[Index]));
		}
		return Bytes;
	};
	const auto AsText = [](const std::vector<std::byte>& Bytes)
	{
		if (Bytes.empty())
		{
			return std::string{};
		}
		return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
	};
	const auto AsSpan = [](const std::vector<std::byte>& Bytes)
	{
		return std::span<const std::byte>(Bytes.data(), Bytes.size());
	};

	FReflectProbeAll Source;
	Source.bFlag  = true;
	Source.I32    = -1234567;
	Source.U32    = 4000000000u;
	Source.I64    = -1234567890123456789ll;
	Source.U64    = 18446744073709551615ull;
	Source.F32    = 0.1f;                  // shortest-representation path: must round-trip BIT-exactly
	Source.F64    = 3.141592653589793;     // ditto for binary64
	Source.Text   = "Maho \xE4\xB9\xA6\xE6\x9E\xB6 \"quoted\" \\ tab\t";
	Source.V2     = Maho::FVec2{ 1.5f, -2.25f };
	Source.V3     = Maho::FVec3{ 0.5f, 0.25f, 8.0f };
	Source.V4     = Maho::FVec4{ 1.0f, 0.5f, 0.25f, 0.125f };
	Source.Guid   = Maho::FAssetGuid{ 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
	Source.Color  = EReflectProbeColor::Green;
	Source.Nested = FReflectProbeNested{ 7, 0.3f, "NestedTag" };
	Source.Numbers = { 3, -1, 4, -1, 5 };
	Source.Items.push_back(FReflectProbeNested{ 1, 0.5f, "One" });
	Source.Items.push_back(FReflectProbeNested{ 2, 1.5f, "Two" });
	Source.TransientValue = 1234.5f;

	for (const Maho::EArchiveFormatType Format :
		{ Maho::EArchiveFormatType::Binary, Maho::EArchiveFormatType::Json })
	{
		const bool bJson = (Format == Maho::EArchiveFormatType::Json);

		std::vector<std::byte> Payload;
		const Maho::FArchiveResult Encoded = Archive->Serialize(Source, Format, Payload);
		Expect(Encoded.bSucceeded && Encoded.SourceVersion == 1 && Encoded.FieldsRead == 16
				&& Encoded.FieldsSkipped == 0 && !Payload.empty(),
			bJson ? "B2/JSON: every non-transient field was written (16 of 17; bTransient skipped)"
				  : "B2/BIN: every non-transient field was written (16 of 17; bTransient skipped)");

		if (bJson)
		{
			const std::string Json = AsText(Payload);
			Expect(Json.find("\"$type\": \"FReflectProbeAll\"") != std::string::npos
					&& Json.find("\"$version\": 1") != std::string::npos,
				"B2/JSON: the document carries '$type' and '$version'");
			Expect(Json.find("\n  \"bFlag\": true,") != std::string::npos,
				"B2/JSON: the output is indented and human/AI readable");
			Expect(Json.find("\"Color\": \"Green\"") != std::string::npos,
				"B2/JSON: an Enum is written by NAME, not by its integer value");
			Expect(Json.find("\"Guid\": \"0123456789abcdeffedcba9876543210\"") != std::string::npos,
				"B2/JSON: a Guid is written as 32 lowercase hex characters (High then Low)");
			Expect(Json.find("\"V3\": [0.5, 0.25, 8]") != std::string::npos,
				"B2/JSON: a Vec3 is a JSON array of numbers");
			Expect(Json.find("TransientValue") == std::string::npos,
				"B2/JSON: a bTransient field never appears in the document");
			Expect(Json.find("\"Tag\": \"One\"") != std::string::npos,
				"B2/JSON: a nested struct is an object, even inside an array");
		}
		else
		{
			Expect(Payload.size() > 4
					&& std::memcmp(Payload.data(), "MARC", 4) == 0,
				"B2/BIN: the stream starts with the 'MARC' magic");
		}

		// Decode into a target that already holds values: every serialized field must be overwritten,
		// and the bTransient one must survive untouched.
		FReflectProbeAll Target;
		Target.I32            = -999;
		Target.Nested.Tag     = "stale";
		Target.Numbers        = { 9, 9, 9, 9, 9, 9 };
		Target.TransientValue = 777.0f;

		const Maho::FArchiveResult Decoded = Archive->Deserialize(Target, Format, AsSpan(Payload));
		Expect(Decoded.bSucceeded && Decoded.SourceVersion == 1 && Decoded.FieldsRead == 16
				&& Decoded.FieldsSkipped == 0 && Decoded.ErrorMessage.empty(),
			bJson ? "B2/JSON: the document decoded (16 fields read, 0 skipped)"
				  : "B2/BIN: the stream decoded (16 fields read, 0 skipped)");
		Expect(SameProbe(Target, Source),
			bJson ? "B2/JSON: every field round-tripped exactly (floats / 64-bit ints / guid halves)"
				  : "B2/BIN: every field round-tripped exactly (floats / 64-bit ints / guid halves)");
		Expect(Target.TransientValue == 777.0f,
			bJson ? "B2/JSON: deserialization left the bTransient field untouched"
				  : "B2/BIN: deserialization left the bTransient field untouched");
	}

	// ── 5) Schema evolution: retired field skipped, new field keeps its default, order restored ──
	const auto ExpectEvolution = [&Archive](Maho::EArchiveFormatType Format, const char* Backend)
	{
		FReflectEvoV1 Old;
		Old.A          = 11;
		Old.B          = 22;
		Old.OldRemoved = 99;

		std::vector<std::byte> Payload;
		const Maho::FArchiveResult Encoded = Archive->Serialize(Old, Format, Payload);
		Expect(Encoded.bSucceeded && Encoded.SourceVersion == 1,
			Backend[0] == 'J' ? "B2/EVO JSON: the V1 object serialized with schema version 1"
							  : "B2/EVO BIN: the V1 object serialized with schema version 1");

		FReflectEvoV2 Upgraded; // NewAdded defaults to 42
		const Maho::FArchiveResult Decoded =
			Archive->Deserialize(Upgraded, Format, std::span<const std::byte>(Payload.data(), Payload.size()));
		Expect(Decoded.bSucceeded && Decoded.SourceVersion == 1 && Decoded.FieldsRead == 2
				&& Decoded.FieldsSkipped == 1,
			Backend[0] == 'J'
				? "B2/EVO JSON: V1 -> V2 read 2 fields and skipped the retired 'OldRemoved'"
				: "B2/EVO BIN: V1 -> V2 read 2 fields and skipped the retired 'OldRemoved'");
		Expect(Upgraded.A == 11 && Upgraded.B == 22 && Upgraded.NewAdded == 42,
			Backend[0] == 'J'
				? "B2/EVO JSON: reordered fields restored exactly and the new field kept its default (42)"
				: "B2/EVO BIN: reordered fields restored exactly and the new field kept its default (42)");

		// The reverse direction: a V2 payload read by the V1 shape.
		FReflectEvoV2 Current;
		Current.A        = 5;
		Current.B        = 6;
		Current.NewAdded = 7;

		std::vector<std::byte> ForwardPayload;
		const Maho::FArchiveResult ForwardEncoded = Archive->Serialize(Current, Format, ForwardPayload);
		Expect(ForwardEncoded.bSucceeded && ForwardEncoded.SourceVersion == 2,
			Backend[0] == 'J' ? "B2/EVO JSON: the V2 object serialized with schema version 2"
							  : "B2/EVO BIN: the V2 object serialized with schema version 2");

		FReflectEvoV1 Downgraded;
		const Maho::FArchiveResult DowngradedResult = Archive->Deserialize(Downgraded, Format,
			std::span<const std::byte>(ForwardPayload.data(), ForwardPayload.size()));
		Expect(DowngradedResult.bSucceeded && DowngradedResult.SourceVersion == 2
				&& DowngradedResult.FieldsSkipped == 1,
			Backend[0] == 'J'
				? "B2/EVO JSON: V2 -> V1 skipped the field the old shape does not know"
				: "B2/EVO BIN: V2 -> V1 skipped the field the old shape does not know");
		Expect(Downgraded.A == 5 && Downgraded.B == 6 && Downgraded.OldRemoved == 0,
			Backend[0] == 'J'
				? "B2/EVO JSON: the old shape restored what it knows and kept its own default"
				: "B2/EVO BIN: the old shape restored what it knows and kept its own default");
	};
	ExpectEvolution(Maho::EArchiveFormatType::Binary, "BIN");
	ExpectEvolution(Maho::EArchiveFormatType::Json, "JSON");

	// ── 6) Malformed input: every one answers false + a message, and never crashes ──────────────
	{
		std::vector<std::byte> GoodBinary;
		Expect(Archive->Serialize(Source, Maho::EArchiveFormatType::Binary, GoodBinary).bSucceeded,
			"B2/BAD: a valid binary stream was produced for the corruption cases");

		std::vector<std::byte> BadMagic = GoodBinary;
		if (!BadMagic.empty())
		{
			BadMagic[0] = static_cast<std::byte>('X');
		}
		FReflectProbeAll Target;
		const Maho::FArchiveResult WrongMagic =
			Archive->Deserialize(Target, Maho::EArchiveFormatType::Binary, AsSpan(BadMagic));
		Expect(!WrongMagic.bSucceeded && !WrongMagic.ErrorMessage.empty(),
			"B2/BAD: a binary stream with a wrong magic is rejected with a message");

		const std::size_t TruncatedBytes =
			(GoodBinary.size() < std::size_t{ 10 }) ? GoodBinary.size() : std::size_t{ 10 };
		const Maho::FArchiveResult Truncated = Archive->Deserialize(Target,
			Maho::EArchiveFormatType::Binary,
			std::span<const std::byte>(GoodBinary.data(), TruncatedBytes));
		Expect(!Truncated.bSucceeded && !Truncated.ErrorMessage.empty(),
			"B2/BAD: a truncated binary stream is rejected instead of walking off the buffer");

		const std::string BrokenJson = "{\"$type\": \"FReflectProbeAll\", \"I32\": ";
		const Maho::FArchiveResult MalformedJson =
			Archive->DeserializeJson(Target, BrokenJson);
		Expect(!MalformedJson.bSucceeded && !MalformedJson.ErrorMessage.empty(),
			"B2/BAD: a truncated JSON document is rejected with a parse error");

		const Maho::FArchiveResult MistypedJson =
			Archive->DeserializeJson(Target, "{\"$type\": \"FReflectProbeAll\", \"I32\": \"not a number\"}");
		Expect(!MistypedJson.bSucceeded && !MistypedJson.ErrorMessage.empty(),
			"B2/BAD: a JSON field with the wrong value type is rejected, naming the field");

		const Maho::FArchiveResult UnknownEnum =
			Archive->DeserializeJson(Target, "{\"$type\": \"FReflectProbeAll\", \"Color\": \"Purple\"}");
		Expect(!UnknownEnum.bSucceeded && !UnknownEnum.ErrorMessage.empty(),
			"B2/BAD: an unknown enumerator name is rejected instead of silently becoming 0");

		const Maho::FArchiveResult Unregistered =
			Archive->DeserializeRaw(&Target, Maho::TypeToken<double>(), Maho::EArchiveFormatType::Json,
				ToBytes("{}"));
		Expect(!Unregistered.bSucceeded && !Unregistered.ErrorMessage.empty(),
			"B2/BAD: an unregistered type is an honest failure, not a crash");

		const Maho::FArchiveResult Empty = Archive->Deserialize(Target, Maho::EArchiveFormatType::Json,
			std::span<const std::byte>{});
		Expect(!Empty.bSucceeded && !Empty.ErrorMessage.empty(),
			"B2/BAD: empty input is rejected with a message");
	}

	// ── 7) The registry is safe under concurrent readers while a writer churns the table ─────────
	{
		std::atomic<int>                   ReadersSucceeded{ 0 };
		std::vector<std::thread>           Readers;
		Readers.reserve(3);
		for (int Reader = 0; Reader < 3; ++Reader)
		{
			Readers.emplace_back([&Reflect, &ReadersSucceeded]()
			{
				for (int Iteration = 0; Iteration < 300; ++Iteration)
				{
					Maho::FReflectTypeDesc Snapshot;
					if (Reflect->GetTypeDescByName("FReflectProbeAll", Snapshot)
						&& Snapshot.TypeName == "FReflectProbeAll" && Snapshot.Fields.size() == 17)
					{
						ReadersSucceeded.fetch_add(1);
					}
					const std::vector<Maho::FReflectTypeDesc> All = Reflect->ListTypes();
					(void)All;
				}
			});
		}
		for (int Iteration = 0; Iteration < 150; ++Iteration)
		{
			Maho::TReflectTypeBuilder<FReflectScratch>("FReflectScratch", 1)
				.Field("Value", &FReflectScratch::Value)
				.Register(*Reflect);
			(void)Reflect->UnregisterType(Maho::TypeToken<FReflectScratch>());
		}
		for (std::thread& Reader : Readers)
		{
			Reader.join();
		}
		Expect(ReadersSucceeded.load() == 900,
			"B2/THREAD: 900 value-copy queries all saw a complete descriptor while a writer churned "
			"the table");
	}

	// ── 8) StandardAssets + VFS: a project type through a memory mount, both backends ───────────
	const Maho::FVFSMountHandle MemoryMount = Vfs->MountMemory("/B2Memory", 20);
	Expect(MemoryMount.IsValid(), "B2/VFS: an in-memory mount point was created");

	Maho::FMaterialAsset Material;
	Material.Name              = "M_B2";
	Material.BaseColor         = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	Material.EmissiveColor     = Maho::FVec3{ 0.125f, 0.25f, 0.5f };
	Material.Metallic          = 0.5f;
	Material.Roughness         = 0.25f;
	Material.bDoubleSided      = true;
	Material.bAlphaBlend       = false;
	Material.AlbedoTextureGuid = Maho::FAssetGuid{ 0x1111111111111111ull, 0x2222222222222222ull };
	Material.NormalTextureGuid = Maho::FAssetGuid{ 0x3333333333333333ull, 0x4444444444444444ull };
	Material.OrmTextureGuid    = Maho::FAssetGuid{};

	{
		std::string Json;
		const Maho::FArchiveResult Encoded = Archive->SerializeJson(Material, Json);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 10 && Encoded.SourceVersion == 1,
			"B2/VFS: the StandardAssets material serialized to JSON (10 fields, schema 1)");
		Expect(Json.find("\"$type\": \"FMaterialAsset\"") != std::string::npos
				&& Json.find("\"Metallic\": 0.5") != std::string::npos,
			"B2/VFS: the JSON document names the project type and keeps its field values readable");

		const std::vector<std::byte> JsonBytes = ToBytes(Json);
		Expect(Vfs->WriteFile("/B2Memory/mat.json", AsSpan(JsonBytes)),
			"B2/VFS: the JSON document was written through the VFS memory mount");
		std::string ReadBack;
		Expect(Vfs->ReadTextFile("/B2Memory/mat.json", ReadBack) && ReadBack == Json,
			"B2/VFS: the document read back byte-for-byte identical (no disk involved)");

		Maho::FMaterialAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->DeserializeJson(Loaded, ReadBack);
		Expect(Decoded.bSucceeded && Decoded.FieldsRead == 10 && Decoded.FieldsSkipped == 0,
			"B2/VFS: the document deserialized back into a fresh FMaterialAsset");
		Expect(Loaded.Name == Material.Name && Loaded.BaseColor.X == Material.BaseColor.X
				&& Loaded.BaseColor.Y == Material.BaseColor.Y
				&& Loaded.BaseColor.W == Material.BaseColor.W
				&& Loaded.EmissiveColor.Z == Material.EmissiveColor.Z
				&& Loaded.Metallic == Material.Metallic && Loaded.Roughness == Material.Roughness
				&& Loaded.bDoubleSided == Material.bDoubleSided
				&& Loaded.bAlphaBlend == Material.bAlphaBlend
				&& Loaded.AlbedoTextureGuid.High == Material.AlbedoTextureGuid.High
				&& Loaded.AlbedoTextureGuid.Low == Material.AlbedoTextureGuid.Low
				&& Loaded.NormalTextureGuid.High == Material.NormalTextureGuid.High
				&& Loaded.OrmTextureGuid == Material.OrmTextureGuid,
			"B2/VFS: every material field came back exactly (guids included)");
	}

	{
		std::vector<std::byte> Binary;
		const Maho::FArchiveResult Encoded =
			Archive->Serialize(Material, Maho::EArchiveFormatType::Binary, Binary);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 10,
			"B2/VFS: the same material serialized to the compact binary backend");
		Expect(Vfs->WriteFile("/B2Memory/mat.marc", AsSpan(Binary)),
			"B2/VFS: the binary stream was written through the VFS memory mount");

		std::vector<std::byte> BinaryBack;
		Expect(Vfs->ReadFile("/B2Memory/mat.marc", BinaryBack) && BinaryBack == Binary,
			"B2/VFS: the binary stream read back byte-for-byte identical");

		Maho::FMaterialAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->Deserialize(Loaded,
			Maho::EArchiveFormatType::Binary, AsSpan(BinaryBack));
		Expect(Decoded.bSucceeded && Loaded.Name == Material.Name
				&& Loaded.BaseColor.X == Material.BaseColor.X
				&& Loaded.Metallic == Material.Metallic
				&& Loaded.AlbedoTextureGuid.Low == Material.AlbedoTextureGuid.Low,
			"B2/VFS: the binary stream deserialized back into an identical material");
	}

	// A prefab is the hard case: an ARRAY of a project-side struct whose ArrayOps live in
	// StandardAssets.dll, serialized from a different module.
	{
		Maho::FPrefabAsset Prefab;
		Prefab.Name = "PF_B2";
		Maho::FPrefabNode Root;
		Root.Name         = "Root";
		Root.ParentIndex  = -1;
		Root.LocalPosition = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Root.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.5f, 0.0f };
		Root.LocalScale   = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
		Root.MeshGuid     = Maho::FAssetGuid{ 0xAAAAAAAABBBBBBBBull, 0xCCCCCCCCDDDDDDDDull };
		Maho::FPrefabNode Child;
		Child.Name         = "Child";
		Child.ParentIndex  = 0;
		Child.LocalPosition = Maho::FVec3{ 0.0f, -0.5f, 0.0f };
		Child.LocalScale   = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		Child.MaterialGuid = Maho::FAssetGuid{ 0x1111111122222222ull, 0x3333333344444444ull };
		Prefab.Nodes = { Root, Child };

		std::string Json;
		const Maho::FArchiveResult Encoded = Archive->SerializeJson(Prefab, Json);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 2,
			"B2/VFS: the prefab serialized (2 top-level fields: Name + Nodes)");
		Expect(Json.find("\"$type\": \"FPrefabNode\"") != std::string::npos,
			"B2/VFS: the array's element type is named in the document, so an AI can read the schema");

		Maho::FPrefabAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->DeserializeJson(Loaded, Json);
		Expect(Decoded.bSucceeded && Loaded.Nodes.size() == 2 && Loaded.Name == Prefab.Name,
			"B2/VFS: the prefab hierarchy came back with both nodes");
		Expect(Loaded.Nodes.size() == 2 && Loaded.Nodes[1].Name == "Child"
				&& Loaded.Nodes[1].ParentIndex == 0
				&& Loaded.Nodes[1].LocalScale.X == 0.5f
				&& Loaded.Nodes[1].MaterialGuid.Low == Child.MaterialGuid.Low
				&& Loaded.Nodes[0].MeshGuid.High == Root.MeshGuid.High,
			"B2/VFS: every node field round-tripped (nested struct array, guids, parent index)");
	}

	// ── 9) Shutdown order: the project plugins withdraw their registrations ─────────────────────
	Expect(Modules.Uninstall("GameWorld"), "B2: GameWorld.dll uninstalled on its own");
	Expect(!Reflect->HasType(Maho::TypeToken<Maho::FTransformComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FVelocityComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FMeshRenderComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FCameraComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FSceneEntityRecord>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FSceneDocument>()),
		"B2/M1: GameWorld::Shutdown withdrew all six component / scene types "
		"(no dangling ArrayOps / metadata)");

	Expect(Modules.Uninstall("StandardAssets"), "B2: StandardAssets.dll uninstalled on its own");
	Expect(!Reflect->HasType(Maho::TypeToken<Maho::FMaterialAsset>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FPrefabNode>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FPrefabAsset>()),
		"B2: StandardAssets::Shutdown withdrew all three asset types");
	Expect(Reflect->GetTypeCount() == ProjectTypeCount + 4 - 9,
		"B2/M1: the table is back to exactly the probe types (nothing leaked from the unloaded plugins)");

	// The archive still works on the surviving probe types after both project plugins are gone.
	{
		std::vector<std::byte> Payload;
		Expect(Archive->Serialize(Source, Maho::EArchiveFormatType::Binary, Payload).bSucceeded,
			"B2: the archive service keeps working after the project plugins were unloaded");
	}

	Expect(Reflect->UnregisterType(Maho::TypeToken<FReflectProbeAll>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectProbeNested>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectEvoV2>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectEvoV1>()),
		"B2: the probe types were withdrawn in reverse registration order");

	Expect(Vfs->Unmount(MemoryMount), "B2/VFS: the memory mount was released");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetReflectRegistry() == nullptr
			&& Maho::GetArchiveService() == nullptr && Maho::GetVFS() == nullptr,
		"B2: UninstallAll unloaded every module and all three services are gone");

	System.Shutdown();
}

// ═══ B5: the transaction / undo-redo service (`Transaction.dll`) + the directory watcher (`FileWatch.dll`) ═══
//
// Two independent mechanisms share one group because the second one's END-TO-END proof is the first one's
// consumer: a directory change is captured, and the captured PATH drives `Script->ReloadModule` and
// `Asset->ReloadAssetAsync`, i.e. the real auto-hot-reload loop an editor would run.
//
// What this group proves:
//   1. generic commands: multi-step Do / Undo / Redo, a new commit clearing the redo stack, and
//      `SetMaxHistory(3)` trimming the oldest entries;
//   2. nesting MERGES (outer + inner = one undo entry) and an `FScopedTransaction` that leaves its scope
//      without `Commit()` cancels the level, running the undo functions in reverse order;
//   3. a REFLECTED struct gets multi-step undo/redo through `CaptureReflectedBefore` +
//      `RecordReflectedChange`, every field is restored exactly (including a `std::string`), a no-op edit
//      is ignored, and `ExportHistoryJson()` emits valid, non-empty JSON;
//   4. a REAL Chinese-named directory is watched asynchronously: `Added` for a `.lua` + a `.masset` is
//      seen by TWO independent cursors, an on-disk overwrite produces `Modified` (debounced), the
//      captured paths drive a live Lua reload (100 -> 200) and asset reload (`leaf-v1` -> `leaf-v2`,
//      with a `Reloaded` lifecycle event), a delete produces `Removed`, and `Unwatch` / `UnwatchAll`
//      return in milliseconds instead of blocking on an in-flight read.
void TestTransactionAndFileWatchPlugin()
{
	// ── 0) Neither service exists before the plugins are installed ───────────────────────────────
	Expect(Maho::GetTransactionService() == nullptr && Maho::GetFileWatchService() == nullptr,
		"B5: no transaction service / file-watch service exists before installation");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference: it must outlive the manager (see the B1 post-mortem).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	// Deliberately scrambled: `Transaction` before BOTH `Reflect` and `Archive`, `FileWatch` before
	// `Paths`, `LuaScript` before `Script`. `InstallBatch` sorts the batch by the declared dependencies.
	const std::array<std::string_view, 11> Batch{ "FileWatch", "Transaction", "LuaScript", "Script",
		"Asset", "Archive", "Reflect", "Name", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Transaction")
			&& Modules.IsInstalled("FileWatch") && Modules.IsInstalled("Reflect")
			&& Modules.IsInstalled("Archive"),
		"B5: Transaction.dll + FileWatch.dll installed from a scrambled batch (next to Reflect/Archive)");

	Maho::ITransactionService* Transaction = Maho::GetTransactionService();
	Maho::IFileWatchService*   Watch       = Maho::GetFileWatchService();
	Maho::IReflectRegistry*    Reflect     = Maho::GetReflectRegistry();
	Maho::IArchiveService*     Archive     = Maho::GetArchiveService();
	Maho::IAssetService*       Asset       = Maho::GetAssetService();
	Maho::IScriptService*      Script      = Maho::GetScriptService();
	Expect(Transaction != nullptr && Watch != nullptr && Reflect != nullptr && Archive != nullptr
			&& Asset != nullptr && Script != nullptr,
		"B5: ITransactionService / IFileWatchService resolved anonymously next to Reflect / Archive / "
		"Asset / Script");
	if (Transaction == nullptr || Watch == nullptr || Reflect == nullptr || Archive == nullptr
		|| Asset == nullptr || Script == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	Expect(Asset->Initialize(), "B5: the AssetIO thread started");

	// ── 1) Generic commands: multi-step undo / redo, redo cleared by a new commit, MaxHistory ────
	{
		int  Value = 0;
		auto RecordTo = [Transaction, &Value](int NewValue, const char* Label)
		{
			const int Old = Value;
			Value         = NewValue;
			Maho::FTransactionAction Action;
			Action.Description = Label;
			Action.DoFn        = [&Value, NewValue]() { Value = NewValue; };
			Action.UndoFn      = [&Value, Old]() { Value = Old; };
			return Transaction->RecordAction(std::move(Action));
		};

		Transaction->ClearHistory();
		Transaction->SetMaxHistory(16);
		Expect(!Transaction->CanUndo() && !Transaction->CanRedo() && Transaction->GetUndoCount() == 0,
			"B5: a fresh history is empty");
		Expect(!Transaction->Undo() && !Transaction->Redo(),
			"B5: Undo / Redo on an empty history answer false");

		Expect(RecordTo(10, "SetTen") && RecordTo(20, "SetTwenty") && RecordTo(30, "SetThirty"),
			"B5: three generic commands were recorded (each as its own transaction)");
		Expect(Value == 30 && Transaction->GetUndoCount() == 3 && !Transaction->IsInTransaction(),
			"B5: their Do actions were already applied by the caller, so no redo ran them again");

		Expect(Transaction->Undo() && Value == 20, "B5: Undo reverted the newest command (30 -> 20)");
		Expect(Transaction->Undo() && Value == 10, "B5: Undo reverted the next one (20 -> 10)");
		Expect(Transaction->GetRedoCount() == 2 && Transaction->CanRedo(),
			"B5: two undone transactions sit on the redo stack");
		Expect(Transaction->Redo() && Value == 20, "B5: Redo re-applied the first undone command");
		Expect(Transaction->Redo() && Value == 30, "B5: Redo re-applied the second undone command");
		Expect(Transaction->GetRedoCount() == 0 && Transaction->GetUndoCount() == 3,
			"B5: the redo stack is empty again and all three transactions are back");

		Expect(Transaction->Undo() && Value == 20, "B5: one Undo left the redo stack non-empty");
		Expect(Transaction->GetRedoCount() == 1, "B5: the redo stack holds exactly one entry");
		Expect(RecordTo(99, "NewBranch"),
			"B5: a NEW commit after an undo succeeded (the classic branch-off-the-history case)");
		Expect(!Transaction->CanRedo() && Transaction->GetRedoCount() == 0,
			"B5: recording a new transaction CLEARED the redo stack");
		Expect(Value == 99 && Transaction->GetUndoCount() == 3,
			"B5: the new command is applied and the undo stack grew back to three");

		// MaxHistory: five more commits with a bound of three keep only the newest three.
		Transaction->ClearHistory();
		Transaction->SetMaxHistory(3);
		Expect(Transaction->GetMaxHistory() == 3, "B5: SetMaxHistory(3) took effect");
		const std::array<const char*, 5> Labels{ "One", "Two", "Three", "Four", "Five" };
		for (std::size_t Index = 0; Index < Labels.size(); ++Index)
		{
			Expect(RecordTo(static_cast<int>(100 + Index), Labels[Index]),
				"B5: a bounded-history command was recorded");
		}
		const std::vector<Maho::FTransactionSummary> Bounded = Transaction->ListUndoStack();
		Expect(Transaction->GetUndoCount() == 3 && Bounded.size() == 3,
			"B5: SetMaxHistory(3) trimmed the stack to its newest three transactions");
		Expect(Bounded.size() == 3 && Bounded[0].Label == "Three" && Bounded[1].Label == "Four"
				&& Bounded[2].Label == "Five" && Bounded[2].ActionCount == 1,
			"B5: the OLDEST two were dropped and the summaries keep id / label / action count");
		Expect(Bounded.size() == 3 && Bounded[0].Label != Bounded[1].Label && Bounded[0].Id < Bounded[2].Id,
			"B5: transaction ids are process-monotonic and survive trimming");
		Transaction->ClearHistory();
		Transaction->SetMaxHistory(16);
	}

	// ── 2) Nesting merges; an RAII scope rolls back what it did not commit ───────────────────────
	{
		int  Counter = 0;
		auto MakeAction = [&Counter](int Delta, const char* Label)
		{
			Maho::FTransactionAction Action;
			Action.Description = Label;
			Action.DoFn        = [&Counter, Delta]() { Counter += Delta; };
			Action.UndoFn      = [&Counter, Delta]() { Counter -= Delta; };
			return Action;
		};

		Transaction->ClearHistory();
		Expect(Transaction->BeginTransaction("Outer"),
			"B5/NEST: the outer transaction opened");
		Expect(Transaction->GetNestingDepth() == 1 && Transaction->IsInTransaction(),
			"B5/NEST: one nesting level is open");
		Counter += 1;
		Expect(Transaction->RecordAction(MakeAction(1, "A")),
			"B5/NEST: the outer level recorded one action");
		Expect(Transaction->BeginTransaction("Inner") && Transaction->GetNestingDepth() == 2,
			"B5/NEST: a nested transaction opened on the same open transaction");
		Counter += 10;
		Expect(Transaction->RecordAction(MakeAction(10, "B")),
			"B5/NEST: the inner level recorded one action");
		Expect(Transaction->CommitTransaction(),
			"B5/NEST: the INNER commit succeeded without pushing a history entry");
		Expect(Transaction->GetUndoCount() == 0 && Transaction->IsInTransaction()
				&& Transaction->GetNestingDepth() == 1,
			"B5/NEST: the inner commit only closed its level (the transaction is still open)");
		Expect(Transaction->CommitTransaction(),
			"B5/NEST: the OUTER commit pushed the merged transaction");
		Expect(!Transaction->IsInTransaction() && Transaction->GetUndoCount() == 1,
			"B5/NEST: two recorded actions became exactly ONE undo entry");
		{
			const std::vector<Maho::FTransactionSummary> Merged = Transaction->ListUndoStack();
			Expect(Merged.size() == 1 && Merged[0].Label == "Outer" && Merged[0].ActionCount == 2,
				"B5/NEST: the merged entry carries the outer label and BOTH actions");
		}
		Expect(Transaction->Undo() && Counter == 0,
			"B5/NEST: one Undo reverted the merged transaction (reverse order, both actions)");
		Expect(Transaction->Redo() && Counter == 11,
			"B5/NEST: one Redo re-applied both actions in recording order");

		// The RAII guard: leaving the scope without Commit() cancels the level and rolls it back.
		Transaction->ClearHistory();
		int Scoped = 0;
		{
			Maho::FScopedTransaction Scope(Transaction, "RAII rolled back");
			Expect(Scope.IsActive() && Transaction->IsInTransaction(),
				"B5/RAII: the scope opened a transaction");
			Scoped += 5;
			Maho::FTransactionAction Action;
			Action.Description = "ScopedEdit";
			Action.DoFn        = [&Scoped]() { Scoped += 5; };
			Action.UndoFn      = [&Scoped]() { Scoped -= 5; };
			Expect(Transaction->RecordAction(std::move(Action)),
				"B5/RAII: the scope recorded one action");
		}
		Expect(!Transaction->IsInTransaction() && Transaction->GetNestingDepth() == 0,
			"B5/RAII: leaving the scope WITHOUT Commit() closed the transaction");
		Expect(Scoped == 0,
			"B5/RAII: the guard auto-cancelled and ran the undo function (the edit was rolled back)");
		Expect(Transaction->GetUndoCount() == 0 && !Transaction->CanUndo(),
			"B5/RAII: a cancelled scope leaves NO history entry behind");

		// The same guard, committed explicitly: nothing is rolled back.
		{
			Maho::FScopedTransaction Scope(Transaction, "RAII committed");
			Scoped += 7;
			Maho::FTransactionAction Action;
			Action.Description = "CommittedEdit";
			Action.DoFn        = [&Scoped]() { Scoped += 7; };
			Action.UndoFn      = [&Scoped]() { Scoped -= 7; };
			Expect(Transaction->RecordAction(std::move(Action)), "B5/RAII: the second scope recorded an action");
			Expect(Scope.Commit(), "B5/RAII: an explicit Commit() pushed the transaction");
			Expect(!Scope.IsActive(), "B5/RAII: a committed scope is disarmed");
		}
		Expect(Scoped == 7 && Transaction->GetUndoCount() == 1 && !Transaction->IsInTransaction(),
			"B5/RAII: the committed scope kept its edit and left exactly one history entry");
		Expect(Transaction->Undo() && Scoped == 0, "B5/RAII: the committed entry undoes normally");

		// An empty transaction is discarded instead of polluting the history.
		Expect(Transaction->BeginTransaction("Nothing happened"), "B5: an empty transaction opened");
		Expect(!Transaction->CommitTransaction(),
			"B5: committing an empty transaction answers false and records nothing");
		Expect(Transaction->GetUndoCount() == 0 && !Transaction->IsInTransaction(),
			"B5: the empty transaction was discarded");
		Expect(!Transaction->CancelTransaction(), "B5: CancelTransaction without an open transaction is false");
	}

	// ── 3) Reflected diff: Reflect + Archive drive multi-step undo/redo of a REAL struct ─────────
	{
		Maho::TReflectTypeBuilder<FTransactionProbe> Builder("FTransactionProbe", 1);
		Builder.FieldVec3("Position", &FTransactionProbe::Position)
			.FieldVec3("Scale", &FTransactionProbe::Scale)
			.Field("Speed", &FTransactionProbe::Speed)
			.Field("Label", &FTransactionProbe::Label)
			.Register(*Reflect);
		Expect(Reflect->HasType(Maho::TypeToken<FTransactionProbe>()),
			"B5/TXN: the sandbox published its own reflected struct for the diff test");

		Transaction->ClearHistory();
		FTransactionProbe Probe;
		std::vector<std::byte> Before;

		Expect(Transaction->CaptureReflectedBefore(Probe, Before) && !Before.empty(),
			"B5/TXN: CaptureReflectedBefore serialized the struct through Archive's binary backend");

		Expect(Transaction->BeginTransaction("Move probe"), "B5/TXN: the position edit opened");
		Probe.Position = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Position"),
			"B5/TXN: the Position change was recorded as a reflected diff");
		Expect(Transaction->CommitTransaction() && Transaction->GetUndoCount() == 1,
			"B5/TXN: the diff became one history entry");

		Expect(Transaction->BeginTransaction("Scale probe"), "B5/TXN: the scale edit opened");
		Expect(Transaction->CaptureReflectedBefore(Probe, Before),
			"B5/TXN: a second before-snapshot was captured");
		Probe.Scale = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
		Probe.Label = "scaled";
		Probe.Speed = 4.5f;
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Scale+Label"),
			"B5/TXN: the Scale / Label / Speed change was recorded");
		Expect(Transaction->CommitTransaction() && Transaction->GetUndoCount() == 2,
			"B5/TXN: the second diff became its own history entry");

		Expect(Transaction->Undo(),
			"B5/TXN: Undo restored the newest reflected diff");
		Expect(Probe.Scale.X == 1.0f && Probe.Scale.Y == 1.0f && Probe.Scale.Z == 1.0f
				&& Probe.Label.empty() && Probe.Speed == 0.0f && Probe.Position.X == 1.0f,
			"B5/TXN: every field of the newest diff came back (vec3 / float / std::string)");
		Expect(Transaction->Undo(), "B5/TXN: Undo restored the older reflected diff");
		Expect(Probe.Position.X == 0.0f && Probe.Position.Y == 0.0f && Probe.Position.Z == 0.0f
				&& Probe.Scale.X == 1.0f,
			"B5/TXN: the older diff restored the default position and kept the untouched scale");
		Expect(Transaction->Redo() && Probe.Position.X == 1.0f && Probe.Position.Z == 3.0f,
			"B5/TXN: Redo re-applied the position diff exactly");
		Expect(Transaction->Redo() && Probe.Scale.X == 2.0f && Probe.Label == "scaled"
				&& Probe.Speed == 4.5f,
			"B5/TXN: Redo re-applied the scale / label / speed diff exactly");

		// A no-op edit must not create a history entry.
		const std::size_t UndoBefore = Transaction->GetUndoCount();
		Expect(Transaction->BeginTransaction("No-op edit"), "B5/TXN: a no-op transaction opened");
		Expect(Transaction->CaptureReflectedBefore(Probe, Before),
			"B5/TXN: a before-snapshot of the unchanged struct was captured");
		Expect(!Transaction->RecordReflectedChange(Probe, Before, "Nothing"),
			"B5/TXN: a before == after diff is IGNORED (RecordReflectedChange answers false)");
		Expect(!Transaction->CommitTransaction(),
			"B5/TXN: the resulting empty transaction was discarded");
		Expect(Transaction->GetUndoCount() == UndoBefore,
			"B5/TXN: the ignored edit did not grow the undo stack");

		// The history export is the human / AI audit surface.
		const std::uint64_t LastIdBefore = Transaction->ListUndoStack().empty()
			? 0
			: Transaction->ListUndoStack().back().Id;
		Expect(Transaction->BeginTransaction("Audit probe"), "B5/TXN: the audit transaction opened");
		Probe.Speed = 9.0f;
		Expect(Transaction->CaptureReflectedBefore(Probe, Before), "B5/TXN: the audit edit captured its before");
		Probe.Speed = 10.0f;
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Speed"), "B5/TXN: the audit edit was recorded");
		Expect(Transaction->CommitTransaction(), "B5/TXN: the audit edit was committed");
		Expect(Transaction->ListUndoStack().back().Id > LastIdBefore,
			"B5/TXN: transaction ids keep increasing (an explicit transaction allocates its own id)");

		const std::string HistoryJson = Transaction->ExportHistoryJson();
		Expect(!HistoryJson.empty() && HistoryJson.front() == '{'
				&& HistoryJson.find('}') != std::string::npos,
			"B5/TXN: ExportHistoryJson returned a non-empty JSON object");
		Expect(HistoryJson.find("\"undoCount\"") != std::string::npos
				&& HistoryJson.find("\"redoCount\"") != std::string::npos
				&& HistoryJson.find("\"nestingDepth\"") != std::string::npos,
			"B5/TXN: the JSON carries the counts and the nesting depth");
		Expect(HistoryJson.find("\"label\": \"Move probe\"") != std::string::npos
				&& HistoryJson.find("\"label\": \"Scale probe\"") != std::string::npos,
			"B5/TXN: the JSON names every transaction by its label (AI-auditable)");
		Expect(HistoryJson.find("\"actions\": 1") != std::string::npos
				&& HistoryJson.find("\"nextTransactionId\"") != std::string::npos,
			"B5/TXN: the JSON reports per-transaction action counts and the next id");
		std::fputs("[B5] Transaction history JSON:\n", stdout);
		std::fputs(HistoryJson.c_str(), stdout);

		Transaction->ClearHistory();
		Expect(Transaction->GetUndoCount() == 0 && Transaction->GetRedoCount() == 0,
			"B5/TXN: ClearHistory dropped every committed transaction");
		Expect(Reflect->UnregisterType(Maho::TypeToken<FTransactionProbe>()),
			"B5/TXN: the probe type was withdrawn from the reflection registry");
	}

	// ── 4) FileWatch: a REAL Chinese-named directory, an async watch, two independent cursors ───
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};
	const auto FoldPath = [](std::string_view Text)
	{
		std::string Folded(Text);
		for (char& Character : Folded)
		{
			if (Character == '\\')
			{
				Character = '/';
			}
			else if (Character >= 'A' && Character <= 'Z')
			{
				Character = static_cast<char>(Character - 'A' + 'a');
			}
		}
		return Folded;
	};
	const auto SameFile = [&FoldPath](std::string_view Left, std::string_view Right)
	{
		return FoldPath(Left) == FoldPath(Right);
	};
	const auto HasEvent = [&SameFile](const std::vector<Maho::FFileWatchEvent>& Events,
		std::string_view Path, Maho::EFileWatchEventType Type)
	{
		for (const Maho::FFileWatchEvent& Event : Events)
		{
			if (Event.Type == Type && SameFile(Event.Path, Path))
			{
				return true;
			}
		}
		return false;
	};
	const auto WriteText = [](const std::filesystem::path& Path, std::string_view Text)
	{
		std::error_code ErrorCode;
		if (!Path.parent_path().empty())
		{
			std::filesystem::create_directories(Path.parent_path(), ErrorCode);
		}
		std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
		if (!Out.is_open())
		{
			return false;
		}
		Out.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		return Out.good();
	};

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxTest" / "B5Watch";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxTest" / "B5Watch";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	const std::filesystem::path WatchDir = Base / PathFromUtf8("书架") / "WatchTest";
	std::filesystem::create_directories(WatchDir, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(WatchDir, ErrorCode),
		"B5/FileWatch: the Chinese-named watch directory (Saved/.../书架/WatchTest) exists on disk");

	const std::string WatchDirUtf8 = ToUtf8(WatchDir);

	Expect(!Watch->WatchDirectory(ToUtf8(Base / "NoSuchDirectory"), true, 30).IsValid(),
		"B5/FileWatch: a missing directory is rejected with an invalid handle");

	const Maho::FFileWatchHandle MainWatch = Watch->WatchDirectory(WatchDirUtf8, true, 30);
	Expect(MainWatch.IsValid() && Watch->GetWatchCount() == 1,
		"B5/FileWatch: WatchDirectory started on the UTF-8 Chinese path (one live watch)");

	constexpr const char* KLuaV1 = R"LUA(local M = {}
function M:Get() return 100 end
return M)LUA";
	constexpr const char* KLuaV2 = R"LUA(local M = {}
function M:Get() return 200 end
return M)LUA";

	const std::filesystem::path LuaPath   = WatchDir / "b5_actor.lua";
	const std::filesystem::path AssetPath = WatchDir / "b5_leaf.masset";
	const std::string           LuaPathUtf8   = ToUtf8(LuaPath);
	const std::string           AssetPathUtf8 = ToUtf8(AssetPath);

	Expect(WriteText(LuaPath, KLuaV1),
		"B5/FileWatch: the .lua file was written into the watched directory");

	Expect(Asset->RegisterAssetType<FHubLeafAsset>(),
		"B5/HotReload: the sandbox published its own asset codec at runtime");
	FHubLeafAsset LeafV1;
	LeafV1.Tag   = "leaf-v1";
	LeafV1.Value = 1;
	const Maho::FAssetGuid LeafGuid = Maho::MakeDeterministicGuid("MahoV2/B5/WatchLeaf");
	const Maho::FAssetExportHandle FirstExport =
		Asset->ExportMassetAsync<FHubLeafAsset>(AssetPathUtf8, LeafGuid, {}, LeafV1);
	Expect(FirstExport.IsValid(),
		"B5/FileWatch: the .masset asset was exported into the watched directory");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(FirstExport) == Maho::EAssetExportState::Succeeded,
		"B5/FileWatch: the .masset export finished on disk");

	// Two cursors, one ring: both must see the SAME sequence of Added events.
	std::uint64_t                      CursorA = 0;
	std::uint64_t                      CursorB = 0;
	std::vector<Maho::FFileWatchEvent> EventsA;
	std::vector<Maho::FFileWatchEvent> EventsB;
	std::vector<Maho::FFileWatchEvent> FreshEvents;
	const auto PumpEvents = [Watch](std::uint64_t& Cursor,
		std::vector<Maho::FFileWatchEvent>& Sink, std::vector<Maho::FFileWatchEvent>& Scratch)
	{
		Watch->ReadEvents(Cursor, Scratch);
		Sink.insert(Sink.end(), Scratch.begin(), Scratch.end());
	};

	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, EventsA, FreshEvents);
			PumpEvents(CursorB, EventsB, FreshEvents);
			if (HasEvent(EventsA, LuaPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsA, AssetPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsB, LuaPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsB, AssetPathUtf8, Maho::EFileWatchEventType::Added))
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		// One final drain so the two cursors really are at the same sequence.
		PumpEvents(CursorA, EventsA, FreshEvents);
		PumpEvents(CursorB, EventsB, FreshEvents);
	}

	Expect(HasEvent(EventsA, LuaPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: cursor A captured Added for the .lua file");
	Expect(HasEvent(EventsA, AssetPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: cursor A captured Added for the .masset file");
	Expect(HasEvent(EventsB, LuaPathUtf8, Maho::EFileWatchEventType::Added)
			&& HasEvent(EventsB, AssetPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: a SECOND independent cursor saw the same Added events (nobody was robbed)");
	Expect(CursorA == CursorB && EventsA.size() == EventsB.size(),
		"B5/FileWatch: both cursors ended at the same sequence with the same event count");
	{
		std::vector<Maho::FFileWatchEvent> UpToDate;
		Watch->ReadEvents(CursorA, UpToDate);
		Expect(UpToDate.empty(),
			"B5/FileWatch: re-reading with an up-to-date cursor yields nothing (a cursor never replays)");
	}
	Expect(EventsA.empty() || EventsA.front().Sequence > 0,
		"B5/FileWatch: every event carries a positive, monotonically increasing sequence");

	// ── 5) The auto-hot-reload loop: capture Modified -> reload the script AND the asset ─────────
	std::string LoadError;
	const Maho::FScriptHandle Actor = Script->LoadModule(LuaPathUtf8, &LoadError);
	Expect(Actor.IsValid(),
		"B5/HotReload: the .lua module loaded from the watched directory");
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[B5] LoadModule error: %s\n", LoadError.c_str());
	}
	const Maho::FScriptCallResult BeforeReload = Script->CallMethod(Actor, "Get");
	Expect(BeforeReload.bSucceeded && BeforeReload.ReturnValue.AsInt() == 100,
		"B5/HotReload: the script answers 100 before the on-disk edit");

	Expect(Asset->ScanContentRoot(WatchDirUtf8) >= 1,
		"B5/HotReload: the content root was scanned and indexed the .masset");
	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(LeafGuid);
	Expect(Request.IsValid(), "B5/HotReload: a streaming request opened for the watched asset guid");
	Asset->WaitForAll();
	const Maho::FAssetHandle LeafHandle = Asset->ResolveGuidHandle(LeafGuid);
	Expect(LeafHandle.IsValid(), "B5/HotReload: the guid resolves to a live asset handle");
	{
		const std::shared_ptr<const FHubLeafAsset> Payload = Asset->Get<FHubLeafAsset>(LeafHandle);
		Expect(Payload != nullptr && Payload->Tag == "leaf-v1" && Payload->Value == 1,
			"B5/HotReload: the asset payload is the version that was on disk (leaf-v1 / 1)");
	}

	// Drain the lifecycle ring so the Reloaded search below only sees the reload.
	std::uint64_t                           LifecycleCursor = 0;
	std::vector<Maho::FAssetLifecycleEvent> LifecycleEvents;
	Asset->ReadLifecycleEvents(LifecycleCursor, LifecycleEvents);

	// Overwrite BOTH files in place, exactly like a text editor / a re-export would.
	Expect(WriteText(LuaPath, KLuaV2),
		"B5/HotReload: the .lua file was overwritten on disk (the return value becomes 200)");
	FHubLeafAsset LeafV2;
	LeafV2.Tag   = "leaf-v2";
	LeafV2.Value = 42;
	const Maho::FAssetExportHandle SecondExport =
		Asset->ExportMassetAsync<FHubLeafAsset>(AssetPathUtf8, LeafGuid, {}, LeafV2);
	Expect(SecondExport.IsValid(), "B5/HotReload: the .masset was re-exported with new content");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(SecondExport) == Maho::EAssetExportState::Succeeded,
		"B5/HotReload: the re-export finished on disk");

	std::vector<Maho::FFileWatchEvent> ModifiedEvents;
	std::string                        CapturedLuaPath;
	std::string                        CapturedAssetPath;
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, ModifiedEvents, FreshEvents);
			for (const Maho::FFileWatchEvent& Event : ModifiedEvents)
			{
				if (Event.Type != Maho::EFileWatchEventType::Modified)
				{
					continue;
				}
				if (CapturedLuaPath.empty() && SameFile(Event.Path, LuaPathUtf8))
				{
					CapturedLuaPath = Event.Path;
				}
				if (CapturedAssetPath.empty() && SameFile(Event.Path, AssetPathUtf8))
				{
					CapturedAssetPath = Event.Path;
				}
			}
			if (!CapturedLuaPath.empty() && !CapturedAssetPath.empty())
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	Expect(!CapturedLuaPath.empty(),
		"B5/HotReload: FileWatch captured a Modified event for the .lua file");
	Expect(!CapturedAssetPath.empty(),
		"B5/HotReload: FileWatch captured a Modified event for the .masset file");
	Expect(CapturedLuaPath.find('\\') == std::string::npos
			&& CapturedLuaPath.find('/') != std::string::npos,
		"B5/HotReload: the captured path is an absolute UTF-8 path with '/' separators");

	// The captured PATH drives the reload -- no path is re-derived by hand here.
	std::string ReloadError;
	Expect(Script->ReloadModule(Actor, CapturedLuaPath, &ReloadError),
		"B5/HotReload: Script->ReloadModule re-read the path FileWatch reported");
	const Maho::FScriptCallResult AfterReload = Script->CallMethod(Actor, "Get");
	Expect(AfterReload.bSucceeded && AfterReload.ReturnValue.AsInt() == 200,
		"B5/HotReload: the reloaded Lua module answers 200 (the on-disk edit is live)");

	Expect(Asset->ReloadAssetAsync(LeafHandle),
		"B5/HotReload: Asset->ReloadAssetAsync re-read the .masset the watcher reported");
	Asset->WaitForAll();
	{
		const std::shared_ptr<const FHubLeafAsset> Reloaded = Asset->Get<FHubLeafAsset>(LeafHandle);
		Expect(Reloaded != nullptr && Reloaded->Tag == "leaf-v2" && Reloaded->Value == 42,
			"B5/HotReload: the asset payload now carries the new content (leaf-v2 / 42)");
	}
	Asset->ReadLifecycleEvents(LifecycleCursor, LifecycleEvents);
	{
		bool bSawReloaded = false;
		for (const Maho::FAssetLifecycleEvent& Event : LifecycleEvents)
		{
			if (Event.Type == Maho::EAssetLifecycleEventType::Reloaded && Event.Handle == LeafHandle
				&& Event.Guid == LeafGuid)
			{
				bSawReloaded = true;
			}
		}
		Expect(bSawReloaded,
			"B5/HotReload: the asset announced a Reloaded event for the STABLE handle / guid");
	}
	Expect(Asset->GetState(LeafHandle) == Maho::EAssetLoadState::Ready,
		"B5/HotReload: the reloaded slot is Ready on the same handle");

	// ── 6) Removed, then the "< 20 ms" exit guarantee ───────────────────────────────────────────
	std::filesystem::remove(LuaPath, ErrorCode);
	Expect(!ErrorCode && !std::filesystem::exists(LuaPath, ErrorCode),
		"B5/FileWatch: the .lua file was deleted from disk");
	std::filesystem::remove(AssetPath, ErrorCode);
	Expect(!ErrorCode && !std::filesystem::exists(AssetPath, ErrorCode),
		"B5/FileWatch: the .masset file was deleted from disk");

	std::vector<Maho::FFileWatchEvent> RemovedEvents;
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, RemovedEvents, FreshEvents);
			if (HasEvent(RemovedEvents, LuaPathUtf8, Maho::EFileWatchEventType::Removed)
				&& HasEvent(RemovedEvents, AssetPathUtf8, Maho::EFileWatchEventType::Removed))
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	Expect(HasEvent(RemovedEvents, LuaPathUtf8, Maho::EFileWatchEventType::Removed),
		"B5/FileWatch: Removed was captured for the .lua file");
	Expect(HasEvent(RemovedEvents, AssetPathUtf8, Maho::EFileWatchEventType::Removed),
		"B5/FileWatch: Removed was captured for the .masset file");

	const Maho::FFileWatchHandle TempWatch = Watch->WatchDirectory(WatchDirUtf8, false, 0);
	Expect(TempWatch.IsValid(), "B5/FileWatch: a second (non-recursive, no-debounce) watch started");
	const auto  UnwatchStart = std::chrono::steady_clock::now();
	Expect(Watch->Unwatch(TempWatch), "B5/FileWatch: Unwatch stopped the second watch");
	const double UnwatchMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - UnwatchStart).count();
	Expect(UnwatchMs < 20.0,
		"B5/FileWatch: Unwatch returned in under 20 ms (it cancels the pending read instead of blocking)");
	Expect(!Watch->Unwatch(TempWatch), "B5/FileWatch: a second Unwatch of the same handle reports false");
	Expect(Watch->GetWatchCount() == 1, "B5/FileWatch: only the main watch is left");

	const auto   UnwatchAllStart = std::chrono::steady_clock::now();
	Watch->UnwatchAll();
	const double UnwatchAllMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - UnwatchAllStart).count();
	Expect(Watch->GetWatchCount() == 0, "B5/FileWatch: UnwatchAll drained every watch");
	Expect(UnwatchAllMs < 200.0,
		"B5/FileWatch: UnwatchAll left every watcher thread promptly (no shutdown hang)");
	std::printf("[B5] FileWatch timing: Unwatch=%.3f ms, UnwatchAll=%.3f ms\n", UnwatchMs, UnwatchAllMs);

	// ── 7) Teardown: release every resource BEFORE the modules unload ───────────────────────────
	Expect(Script->ReleaseModule(Actor), "B5: the reloaded script module was released");
	Expect(Asset->ReleaseLoadRequest(Request), "B5: the streaming request was released");
	Asset->WaitForAll();
	Expect(Asset->UnregisterAssetType("FHubLeafAsset"),
		"B5: the sandbox withdrew its runtime asset codec");
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0 && Asset->GetRegisteredAssetTypeCount() == 0,
		"B5: Asset::Shutdown released every slot and every codec registration");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetTransactionService() == nullptr
			&& Maho::GetFileWatchService() == nullptr && Maho::GetReflectRegistry() == nullptr
			&& Maho::GetArchiveService() == nullptr,
		"B5: UninstallAll unloaded every module and both new services are gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"B5: the temporary watch tree (including the Chinese-named directory) was removed");

	System.Shutdown();
}


// ── B3: deterministic memory foundation (FMemory + global new/delete + frame arena + object pool) ──

/// @brief Test-only `IMalloc` backend: counts every call and allocates from the OS directly.
///
/// It must NOT route back into `FMemory` -- it IS the backend `FMemory` delegates to while installed --
/// so it drops to `_aligned_malloc`, exactly like the built-in backends do.
class FTestCountingMalloc final : public Maho::IMalloc
{
public:
	[[nodiscard]] void* Malloc(std::size_t Size, std::size_t Alignment) noexcept override
	{
		if (Size == 0)
		{
			Size = 1;
		}
		Mallocs.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
		return _aligned_malloc(Size, Alignment);
#else
		void* Block = nullptr;
		return (posix_memalign(&Block, Alignment, Size) == 0) ? Block : nullptr;
#endif
	}

	void Free(void* Ptr) noexcept override
	{
		if (Ptr != nullptr)
		{
			Frees.fetch_add(1, std::memory_order_relaxed);
		}
#if defined(_WIN32)
		_aligned_free(Ptr);
#else
		std::free(Ptr);
#endif
	}

	[[nodiscard]] const char* GetName() const noexcept override { return "FTestCountingMalloc"; }

	std::atomic<std::uint64_t> Mallocs{ 0 };
	std::atomic<std::uint64_t> Frees{ 0 };
};

/// @brief Pool probe: proves `TPoolAllocator<T>::Create` / `Destroy` really run lifetime functions.
struct FPoolProbe
{
	explicit FPoolProbe(std::int32_t InValue) : Value(InValue)
	{
		LiveCount.fetch_add(1, std::memory_order_relaxed);
	}
	~FPoolProbe() { LiveCount.fetch_sub(1, std::memory_order_relaxed); }

	FPoolProbe(const FPoolProbe&)            = delete;
	FPoolProbe& operator=(const FPoolProbe&) = delete;

	std::int32_t                     Value = 0;
	static std::atomic<std::int32_t> LiveCount;
};

std::atomic<std::int32_t> FPoolProbe::LiveCount{ 0 };

[[nodiscard]] constexpr std::size_t MemoryTagIndex(Maho::EMemoryTag Tag) noexcept
{
	return static_cast<std::size_t>(Tag);
}

// Statistics are exact in Debug/Release and compiled out in Shipping (the zero-overhead hot path), so
// every assertion that REQUIRES accounting to move is gated on this; correctness assertions still run.
#if MAHO_WITH_STATS
constexpr bool KMemoryStatsEnabled = true;
#else
constexpr bool KMemoryStatsEnabled = false;
#endif

void TestMemoryFoundation()
{
	using Maho::EMemoryTag;
	using Maho::FMemory;
	using Maho::FMemorySnapshot;

	// 1. Tag plumbing: names, thread-local round trip, nesting.
	Expect(FMemory::GetCurrentTag() == EMemoryTag::Untagged,
		"B3: a fresh thread starts with the Untagged memory tag");
	Expect(std::strcmp(FMemory::GetTagName(EMemoryTag::Asset), "Asset") == 0
			&& std::strcmp(FMemory::GetTagName(EMemoryTag::FrameArena), "FrameArena") == 0
			&& FMemory::GetTagName(static_cast<EMemoryTag>(250)) != nullptr,
		"B3: FMemory::GetTagName answers for every tag and never returns null");
	Expect(FMemory::GetAllocator() != nullptr && std::strcmp(FMemory::GetAllocator()->GetName(), "System") == 0,
		"B3: the default backend is the built-in OS allocator");
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Core);
		Expect(FMemory::GetCurrentTag() == EMemoryTag::Core, "B3: MAHO_MEMORY_SCOPE pushes its tag");
		{
			MAHO_MEMORY_SCOPE(EMemoryTag::UI);
			Expect(FMemory::GetCurrentTag() == EMemoryTag::UI, "B3: a nested scope pushes its own tag");
			{
				MAHO_MEMORY_SCOPE(EMemoryTag::Render);
				Expect(FMemory::GetCurrentTag() == EMemoryTag::Render,
					"B3: three levels of scoped tags stay independent");
			}
			Expect(FMemory::GetCurrentTag() == EMemoryTag::UI, "B3: an inner scope restores the middle tag");
		}
		Expect(FMemory::GetCurrentTag() == EMemoryTag::Core, "B3: the middle scope restores the outer tag");
	}
	Expect(FMemory::GetCurrentTag() == EMemoryTag::Untagged,
		"B3: the outermost scope restored Untagged (no tag leaks out of a scope)");

	// 2. FMemory multi-alignment allocation, exact per-tag accounting, realloc with content preservation.
	const FMemorySnapshot RawBefore = FMemory::CaptureSnapshot();
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Core);
		for (const std::size_t Alignment : { std::size_t{ 16 }, std::size_t{ 64 }, std::size_t{ 256 } })
		{
			void* Block = FMemory::Malloc(1000, Alignment);
			Expect(Block != nullptr, "B3: FMemory::Malloc returned a block");
			Expect(Block != nullptr && (reinterpret_cast<std::uintptr_t>(Block) % Alignment) == 0,
				"B3: FMemory::Malloc honours 16/64/256-byte alignment exactly");
			Expect(FMemory::GetAllocSize(Block) == 1000,
				"B3: FMemory::GetAllocSize reports the requested size without the caller remembering it");
			Expect(FMemory::GetTotalAllocSize(Block) > FMemory::GetAllocSize(Block),
				"B3: FMemory::GetTotalAllocSize includes the header/padding the block really costs");

			std::memset(Block, 0xAB, 1000);
			void* Grown = FMemory::Realloc(Block, 4000, Alignment);
			Expect(Grown != nullptr, "B3: FMemory::Realloc returned a larger block");
			Expect(Grown != nullptr && (reinterpret_cast<std::uintptr_t>(Grown) % Alignment) == 0,
				"B3: FMemory::Realloc kept the requested alignment");
			Expect(FMemory::GetAllocSize(Grown) == 4000, "B3: FMemory::Realloc updated the recorded size");
			Expect(Grown != nullptr && static_cast<const std::uint8_t*>(Grown)[0] == 0xAB
					&& static_cast<const std::uint8_t*>(Grown)[999] == 0xAB,
				"B3: FMemory::Realloc preserved the first 1000 bytes bit for bit");
			FMemory::Free(Grown);
		}

		void* OneByte = FMemory::Malloc(0, 0);
		Expect(OneByte != nullptr, "B3: FMemory::Malloc(0) still returns a usable non-null pointer");
		FMemory::Free(OneByte);
		FMemory::Free(nullptr);
		Expect(true, "B3: FMemory::Free(nullptr) is a safe no-op");
	}
	const FMemorySnapshot RawAfter = FMemory::CaptureSnapshot();
	Expect(!KMemoryStatsEnabled
			|| RawAfter.Tags[MemoryTagIndex(EMemoryTag::Core)].CurrentBytes
				== RawBefore.Tags[MemoryTagIndex(EMemoryTag::Core)].CurrentBytes,
		"B3: every Core-tagged allocation was released -- per-tag live bytes returned to the baseline");
	Expect(!KMemoryStatsEnabled
			|| RawAfter.Tags[MemoryTagIndex(EMemoryTag::Core)].AllocCount
				> RawBefore.Tags[MemoryTagIndex(EMemoryTag::Core)].AllocCount + 6,
		"B3: the per-tag allocation counter observed every malloc/realloc of the block above");

	// 3. Global `operator new` / `delete` REALLY routes into FMemory (the point of the whole override).
	const FMemorySnapshot NewBefore = FMemory::CaptureSnapshot();
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Asset);
		int* Scalar = new int(7);
		Expect(Scalar != nullptr && *Scalar == 7, "B3: plain `new` works under the global override");

		std::vector<int> Growing;
		for (int Index = 0; Index < 4096; ++Index)
		{
			Growing.push_back(Index);
		}
		Expect(Growing.size() == 4096 && Growing[4095] == 4095,
			"B3: a std::vector grew through the global override without corruption");

		std::unique_ptr<double> Owned = std::make_unique<double>(3.5);
		Expect(Owned != nullptr && *Owned == 3.5, "B3: std::make_unique allocated through the override");

		struct alignas(64) FOverAligned
		{
			std::uint8_t Bytes[64] = {};
		};
		FOverAligned* Aligned = new FOverAligned();
		Expect(Aligned != nullptr && (reinterpret_cast<std::uintptr_t>(Aligned) % 64) == 0,
			"B3: alignas(64) new took the std::align_val_t overload and really is 64-byte aligned");
		Aligned->Bytes[63] = 0x5A;
		Expect(Aligned->Bytes[63] == 0x5A, "B3: the over-aligned object is writable end to end");

		const FMemorySnapshot Inside = FMemory::CaptureSnapshot();
		Expect(!KMemoryStatsEnabled
				|| Inside.Tags[MemoryTagIndex(EMemoryTag::Asset)].AllocCount
					>= NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].AllocCount + 6,
			"B3: `new`, vector growth and over-aligned new all landed on the Asset tag");
		Expect(!KMemoryStatsEnabled
				|| Inside.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes
					>= NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes + (4096 * sizeof(int)),
			"B3: the Asset tag's live bytes grew by at least the vector's payload");

		delete Scalar;
		delete Aligned;
	}
	const FMemorySnapshot NewAfter = FMemory::CaptureSnapshot();
	Expect(NewAfter.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes
			== NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes,
		"B3: every Asset-tagged new/delete pair returned the tag's live bytes to exactly zero delta");

	// 4. Cross-DLL heap safety: allocate in SandboxPlugin.dll, release in the EXE, and the reverse.
	{
		Maho::FModuleManager Modules;
		const std::array<std::string_view, 1> Batch{ "SandboxPlugin" };
		const bool bInstalled = Modules.InstallBatch(Batch);
		Expect(bInstalled, "B3: SandboxPlugin.dll installed for the cross-DLL heap test");
		if (bInstalled)
		{
			using FMakeBufferFn   = void* (*)(std::size_t, std::uint64_t);
			using FFreeBufferFn   = void (*)(void*);
			using FReleaseAlienFn = void (*)(void*);

			const auto MakeBuffer   = Modules.GetSymbolAs<FMakeBufferFn>("SandboxPlugin", "SandboxPluginMakeBuffer");
			const auto FreeBuffer   = Modules.GetSymbolAs<FFreeBufferFn>("SandboxPlugin", "SandboxPluginFreeBuffer");
			const auto ReleaseAlien = Modules.GetSymbolAs<FReleaseAlienFn>("SandboxPlugin", "SandboxPluginReleaseAlien");
			Expect(MakeBuffer != nullptr && FreeBuffer != nullptr && ReleaseAlien != nullptr,
				"B3: the cross-DLL heap probe symbols resolved out of SandboxPlugin.dll");

			if (MakeBuffer != nullptr && FreeBuffer != nullptr && ReleaseAlien != nullptr)
			{
				constexpr std::uint64_t KPattern = 0x5A5A5A5A5A5A5A5Aull;
				auto* Buffer = static_cast<std::vector<std::uint64_t>*>(MakeBuffer(2048, KPattern));
				Expect(Buffer != nullptr && Buffer->size() == 2048 && (*Buffer)[0] == KPattern
						&& (*Buffer)[2047] == KPattern,
					"B3: an object ALLOCATED inside SandboxPlugin.dll is readable in the EXE");
				// Released here, in the EXE: only safe because both modules route delete to FMemory.
				delete Buffer;
				Expect(true, "B3: SandboxPlugin.dll allocation released by the EXE with zero heap damage");

				void* FromExe = ::operator new(512);
				Expect(FromExe != nullptr, "B3: the EXE allocated a block with the global operator new");
				ReleaseAlien(FromExe);
				Expect(true, "B3: EXE allocation released inside SandboxPlugin.dll with zero heap damage");

				void* FromDll = MakeBuffer(16, 1);
				Expect(FromDll != nullptr, "B3: SandboxPlugin.dll produced a second object");
				FreeBuffer(FromDll);
				Expect(true, "B3: round trip released its own DLL-side allocation");
			}

			Modules.UninstallAll();
			Expect(Modules.InstalledCount() == 0, "B3: the cross-DLL heap probe plugin unloaded cleanly");
		}
	}

	// 5. Custom IMalloc backend hot swap: new allocations follow the backend, OLD ones still go home.
	{
		FTestCountingMalloc Custom;
		const std::uint64_t CustomMallocsBefore = Custom.Mallocs.load(std::memory_order_relaxed);

		Maho::IMalloc* const Default = FMemory::SetAllocator(&Custom);
		Expect(Default != nullptr && FMemory::GetAllocator() == &Custom,
			"B3: FMemory::SetAllocator installed the custom backend");

		void* CustomBlock = FMemory::Malloc(777, 64);
		Expect(CustomBlock != nullptr
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 1,
			"B3: FMemory::Malloc routed to the custom backend exactly once");

		int* CustomScalar = new int(99);
		Expect(CustomScalar != nullptr && *CustomScalar == 99
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 2,
			"B3: the global operator new routed to the custom backend too");

		Expect(FMemory::SetAllocator(Default) == &Custom,
			"B3: FMemory::SetAllocator returned the backend that was installed before the call");
		Expect(FMemory::GetAllocator() == Default, "B3: the default backend is installed again");

		void* DefaultBlock = FMemory::Malloc(777, 64);
		Expect(DefaultBlock != nullptr
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 2,
			"B3: post-swap allocations never touch the custom backend again");

		const std::uint64_t CustomFreesBefore = Custom.Frees.load(std::memory_order_relaxed);
		FMemory::Free(CustomBlock);
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 1,
			"B3: a pre-swap block was returned to the backend that produced it, not to the current one");
		delete CustomScalar;
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 2,
			"B3: a pre-swap `new` was released by the custom backend after the swap -- zero misrouting");

		FMemory::Free(DefaultBlock);
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 2,
			"B3: a post-swap block was released by the default backend");
	}
	Expect(FMemory::GetAllocator() != nullptr
			&& std::strcmp(FMemory::GetAllocator()->GetName(), "System") == 0,
		"B3: the default backend was restored after the hot-swap test");

	// 6. FFrameArena + TFrameAllocator<T>: 10k elements per frame, zero growth in the steady state.
	{
		using FArenaU64 = std::vector<std::uint64_t, Maho::TFrameAllocator<std::uint64_t>>;

		Maho::FFrameArena Arena;
		std::size_t       PagesAfterWarmup = 0;
		std::size_t       BytesPerFrame    = 0;
		for (int Frame = 0; Frame < 4; ++Frame)
		{
			{
				FArenaU64 Values((Maho::TFrameAllocator<std::uint64_t>(Arena)));
				Values.reserve(10000);
				for (std::uint64_t Index = 0; Index < 10000; ++Index)
				{
					Values.push_back((Index * 3) + 1);
				}

				bool bContentOk = (Values.size() == 10000);
				for (std::uint64_t Index = 0; bContentOk && Index < 10000; ++Index)
				{
					bContentOk = (Values[Index] == ((Index * 3) + 1));
				}

				const std::size_t UsedThisFrame = Arena.GetBytesUsed();
				if (Frame == 0)
				{
					Expect(bContentOk, "B3: 10,000 arena-backed vector elements round-trip exactly");
					Expect(Values.data() != nullptr
							&& (reinterpret_cast<std::uintptr_t>(Values.data()) % alignof(std::uint64_t)) == 0,
						"B3: FFrameArena returned correctly aligned storage for the vector");
					Expect(Arena.GetAllocationCount() >= 1,
						"B3: the 10k-element vector took ONE arena allocation (a Debug build additionally "
						"allocates its container proxy through the same allocator)");
					Expect(UsedThisFrame >= (10000 * sizeof(std::uint64_t)),
						"B3: arena bytes-used covers the vector's whole payload");
					Expect(UsedThisFrame < (10000 * sizeof(std::uint64_t)) + 256,
						"B3: arena overhead is a constant, never per element");
					Expect(Arena.GetPageCount() == 1, "B3: the first frame mapped exactly one page");
					BytesPerFrame = UsedThisFrame;
				}
				else
				{
					Expect(bContentOk, "B3: the arena-backed vector round-trips exactly on a reused page");
					Expect(UsedThisFrame == BytesPerFrame,
						"B3: every reused frame consumes exactly the same number of arena bytes");
				}
			}

			Arena.Reset();
			Expect(Arena.GetBytesUsed() == 0 && Arena.GetAllocationCount() == 0,
				"B3: FFrameArena::Reset rewinds bytes-used and the allocation counter to zero");

			if (Frame == 1)
			{
				PagesAfterWarmup = Arena.GetPageCount();
			}
			else if (Frame > 1)
			{
				Expect(Arena.GetPageCount() == PagesAfterWarmup,
					"B3: the steady state never maps another page (zero system allocation per frame)");
			}
		}
		Expect(PagesAfterWarmup > 0 && Arena.GetPageCount() == PagesAfterWarmup,
			"B3: four frames reused the same arena pages end to end");

		// Arbitrary alignment, then an oversized request: each maps once and is reused afterwards.
		const std::size_t PagesBeforeBig = Arena.GetPageCount();
		void*             Strict = Arena.Allocate(97, 256);
		Expect(Strict != nullptr && (reinterpret_cast<std::uintptr_t>(Strict) % 256) == 0,
			"B3: FFrameArena serves a 256-byte alignment request on a 16-byte-aligned page");
		Arena.Reset();

		void* Big = Arena.Allocate(1024 * 1024, 16);
		Expect(Big != nullptr, "B3: an oversized request still succeeds (it gets a page of its own)");
		const std::size_t PagesAfterBig = Arena.GetPageCount();
		Expect(PagesAfterBig == PagesBeforeBig + 1, "B3: the oversized request mapped exactly one extra page");
		Arena.Reset();
		void* BigAgain = Arena.Allocate(1024 * 1024, 16);
		Expect(BigAgain != nullptr && Arena.GetPageCount() == PagesAfterBig,
			"B3: the oversized page is reused by the next frame instead of being mapped again");

		Arena.ReleaseAll();
		Expect(Arena.GetPageCount() == 0 && Arena.GetBytesCapacity() == 0 && Arena.GetBytesUsed() == 0,
			"B3: FFrameArena::ReleaseAll returned every page to FMemory");
	}

	// 7. FPoolAllocator / TPoolAllocator<T>: O(1) free-list reuse, no chunk growth, no leak.
	{
		constexpr std::size_t KBlocksPerChunk = 128;
		constexpr std::size_t KBlockCount     = 1000;

		Maho::FPoolAllocator Pool(sizeof(FPoolProbe), alignof(FPoolProbe), KBlocksPerChunk);
		std::array<void*, KBlockCount> Blocks{};

		for (std::size_t Index = 0; Index < KBlockCount; ++Index)
		{
			Blocks[Index] = Pool.Allocate();
		}
		Expect(Pool.GetActiveCount() == KBlockCount, "B3: the pool checked out 1,000 blocks");
		Expect(Pool.GetChunkCount() == ((KBlockCount + KBlocksPerChunk - 1) / KBlocksPerChunk),
			"B3: 1,000 blocks came from exactly 8 chunks");

		for (std::size_t Index = 0; Index < KBlockCount; Index += 2)
		{
			Pool.Free(Blocks[Index]);
		}
		Expect(Pool.GetActiveCount() == KBlockCount / 2, "B3: releasing every other block halved the active count");

		const std::size_t ChunksAfterFree = Pool.GetChunkCount();
		for (std::size_t Index = 0; Index < KBlockCount; Index += 2)
		{
			Blocks[Index] = Pool.Allocate();
		}
		Expect(Pool.GetChunkCount() == ChunksAfterFree,
			"B3: the 500 re-allocations came 100% from the free list -- no chunk was mapped");
		Expect(Pool.GetActiveCount() == KBlockCount, "B3: the pool is fully checked out again");

		bool bDistinct = true;
		for (std::size_t Index = 0; Index < KBlockCount && bDistinct; ++Index)
		{
			bDistinct = (Blocks[Index] != nullptr) && Pool.Owns(Blocks[Index]);
		}
		Expect(bDistinct, "B3: every block the pool issued is owned by that pool (no aliasing, no leak)");

		for (void* Block : Blocks)
		{
			Pool.Free(Block);
		}
		Expect(Pool.GetActiveCount() == 0, "B3: every pooled block was returned");
		Expect(Pool.GetCapacity() == (Pool.GetChunkCount() * KBlocksPerChunk),
			"B3: pool capacity equals chunks x blocks per chunk");

		Pool.Reset();
		Expect(Pool.GetActiveCount() == 0 && Pool.GetChunkCount() == ChunksAfterFree,
			"B3: FPoolAllocator::Reset recycles every block while keeping every chunk mapped");

		Maho::TPoolAllocator<FPoolProbe> TypedPool(64);
		std::vector<FPoolProbe*>         Objects;
		Objects.reserve(500);
		for (std::int32_t Index = 0; Index < 500; ++Index)
		{
			FPoolProbe* Object = TypedPool.Create(Index);
			Expect(Object != nullptr, "B3: TPoolAllocator<T>::Create returned a placement-constructed object");
			Objects.push_back(Object);
		}
		Expect(FPoolProbe::LiveCount.load(std::memory_order_relaxed) == 500,
			"B3: 500 pooled objects are alive (their constructors ran)");
		Expect(Objects.front() != nullptr && Objects.front()->Value == 0
				&& Objects.back() != nullptr && Objects.back()->Value == 499,
			"B3: TPoolAllocator<T>::Create forwarded the constructor arguments");
		Expect(TypedPool.GetPool().GetChunkCount() == 8,
			"B3: 500 typed objects fit inside 8 chunks of 64 -- no over-allocation");

		for (FPoolProbe* Object : Objects)
		{
			TypedPool.Destroy(Object);
		}
		Expect(FPoolProbe::LiveCount.load(std::memory_order_relaxed) == 0,
			"B3: every pooled object was destructed exactly once");
		Expect(TypedPool.GetPool().GetActiveCount() == 0, "B3: the typed pool is empty again");
	}

	// 8. Eight threads hammering new/delete + FMemory with per-thread tags.
	{
		constexpr int KThreads    = 8;
		constexpr int KIterations = 5000;

		std::array<std::uint64_t, KThreads> Sums{};
		const FMemorySnapshot ConcurrencyBefore = FMemory::CaptureSnapshot();

		std::array<std::thread, KThreads> Workers;
		for (int ThreadIndex = 0; ThreadIndex < KThreads; ++ThreadIndex)
		{
			Workers[ThreadIndex] = std::thread([ThreadIndex, &Sums]()
			{
				MAHO_MEMORY_SCOPE(Maho::EMemoryTag::Script);
				std::uint64_t Sum = 0;
				for (int Index = 0; Index < KIterations; ++Index)
				{
					const std::size_t Size      = 16 + ((static_cast<std::size_t>(Index) * 37
						+ static_cast<std::size_t>(ThreadIndex) * 11) % 512);
					const std::size_t Alignment = ((Index % 3) == 0) ? 64 : 16;

					void* Block = Maho::FMemory::Malloc(Size, Alignment);
					if (Block != nullptr)
					{
						std::memset(Block, Index & 0xFF, Size);
						Sum += Maho::FMemory::GetAllocSize(Block);
						Maho::FMemory::Free(Block);
					}

					auto* Scalar = new std::uint64_t(static_cast<std::uint64_t>(Index));
					Sum += *Scalar;
					delete Scalar;

					if ((Index % 97) == 0)
					{
						Maho::FScopedMemoryTag Inner(Maho::EMemoryTag::Pool);
						int*                   Scratch = new int[64];
						Scratch[0]                     = Index;
						Sum += static_cast<std::uint64_t>(Scratch[0]);
						delete[] Scratch;
					}
				}
				Sums[static_cast<std::size_t>(ThreadIndex)] = Sum;
			});
		}
		for (std::thread& Worker : Workers)
		{
			Worker.join();
		}

		const FMemorySnapshot ConcurrencyAfter = FMemory::CaptureSnapshot();
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.Tags[MemoryTagIndex(EMemoryTag::Script)].CurrentBytes
					== ConcurrencyBefore.Tags[MemoryTagIndex(EMemoryTag::Script)].CurrentBytes,
			"B3: 8 threads x 5,000 new/delete left the Script tag's live bytes at exactly the baseline");
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.Tags[MemoryTagIndex(EMemoryTag::Pool)].CurrentBytes
					== ConcurrencyBefore.Tags[MemoryTagIndex(EMemoryTag::Pool)].CurrentBytes,
			"B3: the nested Pool-tagged array allocations all returned to the baseline too");
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.TotalAllocCount - ConcurrencyBefore.TotalAllocCount
					>= static_cast<std::uint64_t>(KThreads) * KIterations,
			"B3: the concurrent storm really produced tens of thousands of allocations");

		bool bAllThreadsRan = true;
		for (const std::uint64_t Sum : Sums)
		{
			bAllThreadsRan = bAllThreadsRan && (Sum != 0);
		}
		Expect(bAllThreadsRan, "B3: all 8 threads completed their full allocation loop");
	}
}

} // namespace

// ═══ M1: `.mscene` JSON scene serialization + multi-registry `EnterPlayMode` / `ExitPlayMode` ═══
//
// Three properties, each of which a scene FORMAT has to have before an agent can be trusted with it:
//   1. exactness -- "save -> clear -> load" reproduces the container byte for byte, which is asserted by
//      serializing AGAIN afterwards and comparing the two JSON documents (a single changed float shows
//      up as a diff, so the check cannot be satisfied by "close enough");
//   2. persistence of IDENTITY -- `MeshAssetGuid` / `AlbedoAssetGuid` are in the file and the runtime
//      `AlbedoTexture` device handle is provably NOT (a `frHITextureHandle` is meaningless in another
//      process, and a format that writes one is broken by construction);
//   3. isolation -- play mode mutates positions, creates and destroys entities, and `ExitPlayMode`
//      restores the edit state exactly (the same byte-for-byte comparison proves it).
void TestSceneSerializationAndPlayMode()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	// Deliberately scrambled: `Archive` before `Reflect`, `GameWorld` / `StandardAssets` before both.
	const std::array<std::string_view, 11> Batch{ "StandardAssets", "Archive", "GameWorld", "VFS", "Asset",
		"ECS", "Reflect", "Config", "Name", "Log", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Archive") && Modules.IsInstalled("GameWorld"),
		"M1: the scrambled batch installed GameWorld + StandardAssets + Asset + ECS + Reflect + Archive + "
		"VFS");

	Maho::IGameWorld*          World   = Maho::GetGameWorld();
	Maho::IECSService*         ECS     = Maho::GetECSService();
	Maho::IArchiveService*     Archive = Maho::GetArchiveService();
	Maho::IVirtualFileSystem*  Vfs     = Maho::GetVFS();
	Expect(World != nullptr && ECS != nullptr && Archive != nullptr && Vfs != nullptr,
		"M1: IGameWorld / IECSService / IArchiveService / IVirtualFileSystem are all live");
	if (World == nullptr || ECS == nullptr || Archive == nullptr || Vfs == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	Expect(!World->IsInPlayMode(), "M1: a fresh world is NOT in play mode");
	Expect(Maho::GetRenderKit() == nullptr && Maho::GetAssetService() != nullptr,
		"M1: Asset is installed but RenderKit is not (a pure-CPU host still saves and loads scenes)");

	// ── A scene that exercises all four components and BOTH persistent identities ────────────
	(void)World->RegisterComponent<Maho::FTransformComponent>();
	(void)World->RegisterComponent<Maho::FVelocityComponent>();
	(void)World->RegisterComponent<Maho::FMeshRenderComponent>();
	(void)World->RegisterComponent<Maho::FCameraComponent>();

	const Maho::FAssetGuid MeshGuid{ 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
	const Maho::FAssetGuid AlbedoGuid{ 0x1111222233334444ull, 0x5555666677778888ull };

	Maho::FTransformComponent CameraPose;
	CameraPose.Position = Maho::FVec3{ 0.0f, 3.5f, 12.0f };
	Maho::FCameraComponent CameraLens;
	CameraLens.Target      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	CameraLens.bPrimary    = true;
	const Maho::FEntity CameraEntity =
		World->CreateEntity<Maho::FTransformComponent, Maho::FCameraComponent>(CameraPose, CameraLens);
	Expect(CameraEntity.IsValid(), "M1: the camera entity was created");

	Maho::FTransformComponent MeshPose;
	MeshPose.Position      = Maho::FVec3{ 1.25f, 0.5f, -2.75f };
	MeshPose.RotationEuler = Maho::FVec3{ 0.1f, 0.25f, -0.5f };
	MeshPose.Scale         = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
	Maho::FVelocityComponent MeshVelocity;
	MeshVelocity.LinearVelocity  = Maho::FVec3{ 0.5f, -0.25f, 1.0f };
	MeshVelocity.AngularVelocity = Maho::FVec3{ 0.0f, 0.75f, 0.0f };
	Maho::FMeshRenderComponent MeshRender;
	MeshRender.MeshId          = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere);
	MeshRender.BaseColor       = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	MeshRender.bVisible        = true;
	MeshRender.MeshAssetGuid   = MeshGuid;
	MeshRender.AlbedoAssetGuid = AlbedoGuid;
	const Maho::FEntity FullEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FVelocityComponent, Maho::FMeshRenderComponent>(MeshPose, MeshVelocity, MeshRender);
	Expect(FullEntity.IsValid(), "M1: the fully populated mesh entity was created");

	// A transform-only entity: the `.mscene` must NOT invent components for it on the way back.
	Maho::FTransformComponent BarePose;
	BarePose.Position = Maho::FVec3{ -4.0f, 0.0f, 6.0f };
	const Maho::FEntity BareEntity =
		World->CreateEntity<Maho::FTransformComponent>(BarePose);
	Expect(BareEntity.IsValid() && !World->HasComponent<Maho::FMeshRenderComponent>(BareEntity),
		"M1: a transform-only entity exists (no render component)");

	// A BARE entity (zero components): the sweep must include the empty archetype.
	const Maho::FEntity EmptyEntity = World->CreateEntity();
	Expect(EmptyEntity.IsValid(), "M1: a component-less entity exists");

	const std::size_t EditEntityCount = World->GetEntityCount();
	Expect(EditEntityCount == 4u, "M1: the scene holds exactly four entities");

	// ── 1) SaveSceneToString: a readable, identity-carrying document ─────────────────────────
	std::string EditJson;
	Expect(World->SaveSceneToString(EditJson) && !EditJson.empty(),
		"M1: SaveSceneToString produced a document");
	Expect(EditJson.find("\"$type\": \"FSceneDocument\"") != std::string::npos,
		"M1: the document names its own type (an AI can read the schema)");
	Expect(EditJson.find("\"Entities\"") != std::string::npos
			&& EditJson.find("\"FSceneEntityRecord\"") != std::string::npos,
		"M1: the document holds a reflected array of entity records");
	Expect(EditJson.find("MeshAssetGuid") != std::string::npos
			&& EditJson.find("AlbedoAssetGuid") != std::string::npos,
		"M1: the PERSISTENT asset identities are in the file");
	Expect(EditJson.find("AlbedoTexture") == std::string::npos,
		"M1: the runtime device handle (`AlbedoTexture`, bTransient) is NOT in the file");
	Expect(EditJson.find("ComponentMask") != std::string::npos,
		"M1: every record states which components it owns");
	{
		Maho::FSceneDocument Document;
		const Maho::FArchiveResult Parsed = Archive->DeserializeJson(Document, EditJson);
		Expect(Parsed.bSucceeded && Document.SchemaVersion == 1 && Document.Entities.size() == 4u,
			"M1: the document deserializes back into 4 records with schema version 1");
		Expect(Document.Name == "DefaultGameWorld",
			"M1: the document carries the source container's name");
	}

	// ── 2) SaveSceneFile: physical AND VFS paths ─────────────────────────────────────────────
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxSceneTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxSceneTest";
	}
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"M1: the temporary scene directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const std::filesystem::path SceneFile = Base / "Sandbox.mscene";
	Expect(World->SaveSceneFile(ToUtf8(SceneFile)),
		"M1: SaveSceneFile wrote the document to a PHYSICAL path");
	Expect(std::filesystem::exists(SceneFile, ErrorCode),
		"M1: the `.mscene` file really exists on disk");
	{
		std::ifstream SceneStream(SceneFile, std::ios::binary);
		std::string   OnDisk;
		if (SceneStream.is_open())
		{
			OnDisk.assign(std::istreambuf_iterator<char>(SceneStream),
				std::istreambuf_iterator<char>());
		}
		Expect(!OnDisk.empty() && OnDisk == EditJson,
			"M1: the file's bytes ARE the serialized document");
	}

	const Maho::FVFSMountHandle SceneMount = Vfs->MountPhysical("/", ToUtf8(Base), 0, false);
	Expect(SceneMount.IsValid(), "M1: a writable VFS mount was created over the temporary directory");
	Expect(World->SaveSceneFile("/Sandbox.mscene"),
		"M1: SaveSceneFile wrote the document through a VFS path");
	Expect(Vfs->Exists("/Sandbox.mscene"), "M1: the VFS path resolves to the written file");

	// ── 3) Clear -> Load: byte-for-byte exact restoration ───────────────────────────────────
	World->Clear();
	Expect(World->GetEntityCount() == 0u, "M1: Clear() emptied the container");

	Expect(World->LoadSceneFile(ToUtf8(SceneFile)), "M1: LoadSceneFile read the physical document back");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the load restored every entity (4 of 4)");

	std::string RoundTripJson;
	Expect(World->SaveSceneToString(RoundTripJson) && RoundTripJson == EditJson,
		"M1: HARD: save -> clear -> load -> save produced a BYTE-IDENTICAL document "
		"(every position / rotation / scale / colour / guid / mask survived)");

	// The per-record detail the equality above already implies, asserted explicitly so a format change
	// that silently DROPPED the guids could not be hidden by a matching second bug.
	{
		std::vector<Maho::FMeshRenderComponent> Meshes;
		(void)World->Query().WithAll<Maho::FMeshRenderComponent>().ForEach(
			[&Meshes](Maho::FEntity Entity, const Maho::FMeshRenderComponent& Mesh)
			{
				(void)Entity;
				Meshes.push_back(Mesh); // a VALUE copy: the row pointer is only valid inside the sweep
			});
		Expect(Meshes.size() == 1u, "M1: exactly one entity carries a render component after the load");
		if (Meshes.size() == 1u)
		{
			const Maho::FMeshRenderComponent& Mesh = Meshes.front();
			Expect(Mesh.MeshAssetGuid.High == MeshGuid.High && Mesh.MeshAssetGuid.Low == MeshGuid.Low,
				"M1: MeshAssetGuid round-tripped exactly");
			Expect(Mesh.AlbedoAssetGuid.High == AlbedoGuid.High
					&& Mesh.AlbedoAssetGuid.Low == AlbedoGuid.Low,
				"M1: AlbedoAssetGuid round-tripped exactly");
			Expect(Mesh.MeshId == static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere)
					&& Mesh.BaseColor.Z == 0.75f,
				"M1: the built-in MeshId and the base colour round-tripped");
			Expect(!Mesh.AlbedoTexture.IsValid(),
				"M1: the transient albedo handle came back INVALID (nothing device-shaped was written)");
		}
	}

	// A merge load (`bClearFirst == false`) doubles the scene instead of replacing it.
	Expect(World->LoadSceneFile("/Sandbox.mscene", false),
		"M1: LoadSceneFile also reads a VFS path (merge mode)");
	Expect(World->GetEntityCount() == EditEntityCount * 2u,
		"M1: bClearFirst == false MERGED the document into the live container");

	World->Clear();
	Expect(World->LoadSceneFile("/Sandbox.mscene") && World->GetEntityCount() == EditEntityCount,
		"M1: a subsequent clear + VFS load restored the single scene again");

	// ── 4) Play mode: an isolated clone, and a spotless rollback ────────────────────────────
	std::string BeforePlayJson;
	Expect(World->SaveSceneToString(BeforePlayJson) && BeforePlayJson == EditJson,
		"M1: the edit state is the original scene again before play mode starts");

	Expect(World->EnterPlayMode() && World->IsInPlayMode(), "M1: EnterPlayMode switched the active world");
	Expect(ECS->GetRegistryCount() == 2u, "M1: play mode created a SECOND registry");
	Expect(World->GetRegistry() != World->GetDefaultRegistry()
			&& World->GetRegistry()->GetName() == "PlayWorld",
		"M1: 'PlayWorld' is now the active container");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the play clone holds every edit-state entity");
	Expect(World->EnterPlayMode(), "M1: a second EnterPlayMode is idempotent (still 2 registries)");
	Expect(ECS->GetRegistryCount() == 2u, "M1: the idempotent call did not create a third container");

	// Mutate the play world the way gameplay would: move everything, spawn, destroy.
	std::vector<Maho::FEntity> PlayEntities;
	std::vector<Maho::FEntity> ToDestroy;
	(void)World->Query().WithAll<Maho::FTransformComponent>().ForEach(
		[&PlayEntities](Maho::FEntity Entity, Maho::FTransformComponent& Transform)
		{
			Transform.Position.Y += 100.0f;
			PlayEntities.push_back(Entity);
		});
	Expect(PlayEntities.size() == 3u, "M1: three play entities carry a transform");
	Expect(!PlayEntities.empty() && World->GetComponent<Maho::FTransformComponent>(PlayEntities.front())
			!= nullptr,
		"M1: the play copy is writable");
	ToDestroy.push_back(PlayEntities.front());
	for (Maho::FEntity Entity : ToDestroy)
	{
		(void)World->DestroyEntity(Entity);
	}
	for (int Index = 0; Index < 5; ++Index)
	{
		Maho::FTransformComponent Spawned;
		Spawned.Position = Maho::FVec3{ static_cast<float>(Index), 7.0f, 0.0f };
		(void)World->CreateEntity<Maho::FTransformComponent>(Spawned);
	}
	Expect(World->GetEntityCount() == EditEntityCount - 1u + 5u,
		"M1: gameplay changed the play world's entity set (destroyed 1, created 5)");
	{
		std::string PlayJson;
		Expect(World->SaveSceneToString(PlayJson) && PlayJson != EditJson,
			"M1: the play world's own scene provably differs from the edit state");
	}

	// ── 5) ExitPlayMode: the edit state is untouched, down to the byte ──────────────────────
	Expect(World->ExitPlayMode() && !World->IsInPlayMode(),
		"M1: ExitPlayMode left play mode");
	Expect(ECS->GetRegistryCount() == 1u, "M1: the 'PlayWorld' container was destroyed");
	Expect(World->GetRegistry() == World->GetDefaultRegistry(),
		"M1: the active container is the edit state again");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: HARD: the edit state's entity count is exactly what it was before play mode");
	{
		std::string AfterPlayJson;
		Expect(World->SaveSceneToString(AfterPlayJson),
			"M1: the edit state still serializes after play mode");
		Expect(AfterPlayJson == BeforePlayJson,
			"M1: HARD: every entity and every component value is BIT-IDENTICAL to the pre-play scene "
			"(play mode wrote nothing back)");
	}
	Expect(!World->ExitPlayMode(), "M1: ExitPlayMode outside play mode answers false");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the failed ExitPlayMode did not touch the edit state");

	// ── Teardown ────────────────────────────────────────────────────────────────────────────
	Expect(Vfs->Unmount(SceneMount), "M1: the temporary VFS mount was released");

	std::error_code CleanupError;
	(void)std::filesystem::remove_all(Base, CleanupError);
	Expect(!std::filesystem::exists(Base, CleanupError),
		"M1: the temporary scene directory was removed");

	System.Wait();
	Modules.UninstallAll();
	Expect(Maho::GetGameWorld() == nullptr && Maho::GetECSService() == nullptr
			&& Maho::GetArchiveService() == nullptr && Maho::GetVFS() == nullptr
			&& Modules.InstalledCount() == 0,
		"M1: UninstallAll unloaded every module and dropped every service");
	System.Shutdown();
}

/// @brief S1.1: the headless cursor-lock state machine and the frame-tagged relative mouse deltas.
///
/// Headless is exactly the mode where this is assertable end to end with zero OS side effects: the
/// platform records the REQUEST (and publishes it in every `FInputFrame`) but never calls
/// `ShowCursor` / `ClipCursor`, so the test proves the state machine without ever being able to trap
/// the user's mouse. The windowed half of the contract (hide + clip + auto-release on focus loss) is
/// the same one function, gated on `bWindowFocused`.
void TestPlatformCursorLockHeadless()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPlatform() == nullptr,
		"Platform cursor lock: no IPlatform service before Install");

	// Deliberately an unordered batch: the module manager seeds Log -> Config -> Paths and then Platform,
// exactly like `TestECSPluginStandalone` does. Platform itself declares no runtime dependency.
	const std::array<std::string_view, 4> Batch{ "Platform", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Platform"),
		"Platform cursor lock: Platform.dll installed from an unordered batch");

	Maho::IPlatform* Platform = Maho::GetPlatform();
	Expect(Platform != nullptr, "Platform cursor lock: IPlatform resolved anonymously");
	if (Platform == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc Desc{};
	Desc.Title     = "MahoV2 Platform cursor-lock headless probe";
	Desc.Width     = 320;
	Desc.Height    = 200;
	Desc.bHeadless = true;
	Expect(Platform->CreateWindow(Desc) && Platform->IsHeadless(),
		"Platform cursor lock: a headless platform context was created (no pump thread, no Win32 call)");

	std::uint64_t                  Cursor = 0;
	std::vector<Maho::FInputFrame> Frames;

	Expect(!Platform->IsCursorLocked(), "Platform cursor lock: a fresh context starts unlocked");
	Platform->SetCursorLocked(true);
	Expect(Platform->IsCursorLocked(),
		"Platform cursor lock: SetCursorLocked(true) is reflected by IsCursorLocked()");

	Platform->PollEvents(1);
	Frames.clear();
	Platform->ReadInputFrames(Cursor, Frames);
	Expect(Frames.size() == 1 && Frames[0].FrameNumber == 1,
		"Platform cursor lock: PollEvents published exactly one frame-tagged snapshot");
	if (!Frames.empty())
	{
		Expect(Frames[0].bCursorLocked,
			"Platform cursor lock: the published FInputFrame is self-describing (bCursorLocked == true)");
		Expect(Frames[0].MouseDeltaX == 0.0f && Frames[0].MouseDeltaY == 0.0f,
			"Platform cursor lock: a headless frame carries zero relative mouse delta (nothing invented)");
		Expect(Frames[0].Events.empty(),
			"Platform cursor lock: a headless frame carries no input events");
	}

	Platform->SetCursorLocked(false);
	Expect(!Platform->IsCursorLocked(),
		"Platform cursor lock: SetCursorLocked(false) clears the request");
	Platform->PollEvents(2);
	Frames.clear();
	Platform->ReadInputFrames(Cursor, Frames);
	Expect(Frames.size() == 1 && !Frames[0].bCursorLocked,
		"Platform cursor lock: the next snapshot reports the unlocked state");

	// The teardown guarantee: a destroyed window can never leave a lock (or a clip) behind.
	Platform->SetCursorLocked(true);
	Platform->DestroyWindow();
	Expect(!Platform->IsCursorLocked(),
		"Platform cursor lock: DestroyWindow clears the lock request (ClipCursor is always released)");

	Modules.UninstallAll();
	Expect(Maho::GetPlatform() == nullptr,
		"Platform cursor lock: UninstallAll withdrew the IPlatform service");
}

int main()
{
	Maho::InstallFatalHandlers();

	TestMemoryFoundation();
	TestThreadedServerAffinityAndInvoke();
	TestDecentralizedTaskGraphStress();
	TestAccessLedgerSpanAliasingAndGC();
	TestChunkedParallelForAndTrace();
	TestParallelEventChannel();
	TestAnonymousPluginLifecycle();
	TestMiniEngineEndToEnd();
	TestInterfaceMathAndStructure();
	TestECSPluginStandalone();
	TestGameWorldAndSceneMirror();
	TestUIPluginStandalone();
	TestGenericAssetPluginStandalone();
	TestMassetContainerStandalone();
	TestAssetManagerHub();
	TestStandardAssetsHubStreaming();
	TestScriptAndLuaPlugin();
	TestVFSPlugin();
	TestReflectAndArchivePlugin();
	TestTransactionAndFileWatchPlugin();
	TestSceneSerializationAndPlayMode();
	TestPlatformCursorLockHeadless();

	std::printf("[MahoV2 Sandbox] checks=%d failures=%d\n", GChecks, GFailures);
	return (GFailures == 0) ? 0 : 1;
}
