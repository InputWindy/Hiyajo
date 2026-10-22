/// @file
/// @brief The DERIVATION: turning declared MEMORY ACCESSES into the predecessor keys a node is submitted with.
///
/// The declarations themselves live one layer down (`Core/Task/Region.h`): a region is a type, an access is a
/// type, and a declaration is a type list. What is here is the one piece of STATEFUL machinery that reads them:
/// the ledger -- which remembers who touched what and derives "these earlier keys must run first".
///
/// ## Two halves, and only the second is machinery
///
///   1. a DECLARATION says which memory a piece of work touches. It is TYPE-LEVEL on purpose -- the work's
///      regions are concrete C++ types in a type list (`TDecl::List`), so the compiler resolves every name;
///   2. a LEDGER derives, from those declarations, which earlier keys a new item must wait for.
///
/// ## The unit of scheduling IS the function -- so one access lasts the whole call
///
/// The graph sees a closure and nothing inside it: a helper a body calls is invisible to it, and that is
/// deliberate (the NODE is the unit, not the statement). An access therefore lasts the whole call, and a
/// callee's accesses belong to its caller -- which is what `MAHO_ACCESS_INCLUDE` states. The union is the
/// declaration, not an approximation of a finer one.
///
/// Two consequences, both accepted and both explicit:
///
///   * the declaration must be COMPLETE: a callee whose accesses were never pulled in is a missing edge,
///     i.e. a race, and nothing at run time can notice. That is why a debug audit -- comparing what a body
///     actually touched against what it declared -- is NOT built yet (design D29): the declaration has to be settled first, and a verifier is a diagnostic, never a source of edges;
///   * the order is CONSERVATIVE: a caller holds its regions for its whole call, not only across the callee.
///
/// ## No clock of its own
///
/// The ledger needs exactly two pieces of time information, and it takes each one where it is needed, from the
/// party that owns it: **how old is too old** (a POLICY, given once at construction: `FramesInFlight`, the same
/// K the dispatcher and the graph's phase ring use) and **which frame an access belongs to** (an INPUT, carried
/// by every `Record`/`Exempt` call). Anything older than K frames is dropped as the region is walked, and that
/// is CORRECT rather than lossy -- the dispatcher only opens a frame after waiting for frame `F - K`, so
/// everything older is provably complete.
#pragma once


#include <Core/Fatal.h>
#include <Core/Task/Access.h>
#include <Core/Task/Declaration.h>
#include <Core/Task/Region.h>
#include <Core/Task/TaskBuilder.h>
#include <Core/TypeList.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace Maho
{
namespace Core
{

// ── 4. the derivation ──────────────────────────────────────────────────────────────────────────────────
//
// What a derivation produces is `FTaskEdges` (`Core/Task/TaskBuilder.h`) -- the SAME type a recording stores a
// thunk for and a submit hands to the graph. One vocabulary across the seam, so "derived predecessors" cannot
// drift from "the edges a node carries".

/// @brief Remembers who touched what memory -- the ordering FRONTIER of every region -- and derives an item's
///        predecessors from it.
///
/// ## It has no clock of its own, on purpose
///
/// The ledger needs exactly two pieces of time information, and it takes each one where it is needed, from the
/// party that owns it:
///
///   * **how old is too old** -- a POLICY, given once at construction (`FramesInFlight`, the same K the
///     dispatcher and the graph's phase ring use);
///   * **which frame an access belongs to** -- an INPUT, carried by the `Record`/`Exempt` call.
///
/// So there is no `BeginGeneration` and no `Forget`: nothing to advance, and nothing to retire by name.
/// Anything older than K frames is dropped as the region is walked, and that is CORRECT rather than lossy --
/// a key older than K frames is provably complete (the dispatcher waits for frame - K before opening a frame),
/// and a key the graph can no longer resolve means "already completed" to it (see `Core/Task/TaskGraph.h`).
///
/// (Forgetting the clock is a lesson, not a shortcut: a component should take the minimal time input at the
/// call that needs it, and never own a clock somebody else already owns -- two clocks for one notion is what
/// makes "keep them in step" a rule nobody can check.)
class FMemoryAccessLedger
{
public:
	/// @brief Builds a ledger that drops accessors older than `FramesInFlight` frames.
	/// @param FramesInFlight How many frames may overlap (at least 1; the dispatcher's K, from ONE source).
	explicit FMemoryAccessLedger(std::size_t FramesInFlight = 2);

	/// @brief Declares that `(Region, From, To)` is ORDAINED BY THE CALLER: no edge is derived for it.
	///
	/// The exemption is as old as the frame it was declared in: after K frames both keys are provably complete,
	/// so the exemption goes -- otherwise this table would grow with the frame count.
	/// @param Region The region token.
	/// @param From The earlier key.
	/// @param To The later key.
	/// @param Frame The frame these keys belong to (the ledger's only notion of time).
	void Exempt(const void* Region, FTaskKey From, FTaskKey To, std::uint64_t Frame, const void* Instance = nullptr);

	/// @brief Derives the predecessors of one piece of work, from what it DECLARED it touches.
	///
	/// Walking the declaration also AGES the regions it touches: accessors older than K frames are dropped here,
	/// which is what keeps the ledger bounded without anyone calling `Forget`.
	/// @tparam TDecl The declaration (must have one -- see `CHasDeclaredAccesses`).
	/// @param Key Its key (already computed by the caller -- this layer never invents a key).
	/// @param Frame The frame it belongs to.
	/// @param Instances Which copy of each region the work touches (the object, plus any element overrides).
	/// @return The earlier keys it must wait for.
	template <typename TDecl>
		requires CHasDeclaredAccesses<TDecl>
	[[nodiscard]] FTaskEdges Record(FTaskKey Key, std::uint64_t Frame, const FInstanceSet& Instances)
	{
		using FDeclaredList = typename TDecl::List;   // the declaration, as the compiler composed it
		PruneExemptions(Frame);
		FTaskEdges Result;
		ApplyAll(Result, Key, Frame, Instances, FDeclaredList{});
		return Result;
	}

	/// @brief The same, for the ordinary case: one object is the instance of every per-instance region.
	///
	/// What a caller that drives a node BY HAND uses when no region is an `Element`; it is exactly
	/// `Record(Key, Frame, FInstanceSet{ Instance })`.
	/// @tparam TDecl The declaration.
	/// @param Key Its key.
	/// @param Frame The frame it belongs to.
	/// @param Instance The object it runs on (null: a region with one copy in total).
	/// @return The earlier keys it must wait for.
	template <typename TDecl>
		requires CHasDeclaredAccesses<TDecl>
	[[nodiscard]] FTaskEdges Record(FTaskKey Key, std::uint64_t Frame, const void* Instance = nullptr)
	{
		FInstanceSet Instances;
		Instances.Reset(Instance);
		return Record<TDecl>(Key, Frame, Instances);
	}

	/// @brief How many accessors are remembered (diagnostics: it must not grow with the frame count).
	/// @return The entry count.
	[[nodiscard]] std::size_t Count() const noexcept;

private:
	/// @brief One tracked accessor: the key that touched a region, and which frame it did it in.
	struct FAccessor
	{
		/// @brief The key that touched it (never invented here: the caller computed it).
		FTaskKey Key = INDEX_NONE;

		/// @brief The frame it happened in (the only time this ledger knows).
		std::uint64_t Frame = 0;
	};

	/// @brief What the ledger remembers about ONE region (see the file comment's state machine).
	struct FRegionState
	{
		/// @brief Whether `Writer` names anything (it is dropped once it is older than K frames).
		bool bHasWriter = false;

		/// @brief The most recent write to the region.
		FAccessor Writer{};

		/// @brief The reads that followed it (they survive the writer ageing out: a reader still has to be
		///        ordered against the next writer).
		std::vector<FAccessor> ReadersSince;
	};

	/// @brief One pair the caller says it synchronizes itself, and the frame it was declared in.
	struct FExemption
	{
		/// @brief The region token the pair is about.
		const void* Region = nullptr;

		/// @brief Which copy of that region the pair is about (null = a singleton region).
		const void* Instance = nullptr;

		/// @brief The earlier key of the pair.
		FTaskKey From = INDEX_NONE;

		/// @brief The later key of the pair.
		FTaskKey To = INDEX_NONE;

		/// @brief The frame the pair belongs to (it expires K frames later).
		std::uint64_t Frame = 0;
	};

	/// @brief Whether the caller exempted this exact pair.
	/// @param Region The region token.
	/// @param From The earlier key.
	/// @param To The later key.
	/// @return True when an exemption names exactly this pair.
	[[nodiscard]] bool IsExempt(const void* Region, const void* Instance, FTaskKey From, FTaskKey To) const;

	/// @brief Drops a region's accessors that are older than K frames (they are provably complete).
	/// @param State The region's state (modified in place).
	/// @param Frame The frame being recorded (the ledger's only notion of time).
	void PruneRegion(FRegionState& State, std::uint64_t Frame) const;

	/// @brief Drops the exemptions older than K frames (after that both of their keys are complete).
	/// @param Frame The frame being recorded.
	void PruneExemptions(std::uint64_t Frame);

	/// @brief Reports (once) that an exemption broke the writer chain -- a later writer would race the writer
	///        it no longer names.
	/// @param Region The region whose chain broke.
	void ReportChainBreak(const void* Region) const;

	/// @brief Runs the state machine for ONE access of `Key`: the pack expansion over a declaration's list
	///        calls this once per access, so an included declaration's accesses are ordered exactly like the
	///        item's own.
	/// @param OutResult The result being built (predecessors are appended).
	/// @param Key The item's key.
	/// @param Frame The frame it belongs to.
	/// @param Access The one access to apply.
	/// @note A read is ordered after the region's current WRITER (and an earlier read exempts it); a write after
	///       everything. There is no hand-off or lifetime mode here yet: the declaration layer speaks only
	///       read/write (`Core/Task/Access.h`), and `Exempt` is the per-pair escape hatch.
	void ApplyAccess(FTaskEdges& OutResult, FTaskKey Key, std::uint64_t Frame,
		const FMemoryAccess& Access);

	/// @brief Expands a declaration's type list into one `ApplyAccess` per access (compile-time, no array).
	///
	/// The INSTANCE half of `(region, instance)` is decided here, and only here: an `Element` access takes the
	/// copy the supply reported for that region; an `Object` access takes the object the node runs on -- which
	/// is null for a region that has only one copy in total (a bare `MAHO_DECLARE_REGION`).
	/// @tparam TAccesses The declared access types.
	/// @param OutResult The result being built.
	/// @param Key The item's key.
	/// @param Frame The frame it belongs to.
	/// @param Instances Which copy of each region this node touches.
	template <typename... TAccesses>
	void ApplyAll(FTaskEdges& OutResult, FTaskKey Key, std::uint64_t Frame,
		const FInstanceSet& Instances, TTypeList<TAccesses...>)
	{
		// One instance per access: the element the supply reported (`Element`), or the object / the region
		// itself (`Object`).
		const auto InstanceOf = [&Instances](const auto& Tag) noexcept -> const void*
		{
			using FAccess = std::remove_cvref_t<decltype(Tag)>;
			if constexpr (FAccess::Granularity == EMemoryGranularity::Element)
			{
				return Instances.For(RegionToken<typename FAccess::FRegion>());
			}
			else if constexpr (IsPerInstanceRegion<typename FAccess::FRegion>)
			{
				return Instances.Default();
			}
			else
			{
				return nullptr;      // a region with one copy in total: the region itself is the instance
			}
		};

		(ApplyAccess(OutResult, Key, Frame,
			FMemoryAccess{ RegionToken<typename TAccesses::FRegion>(), InstanceOf(TAccesses{}),
				TAccesses::Mode }), ...);
	}

	/// @brief How many frames may overlap: anything older is dropped (the same K the dispatcher uses).
	std::size_t FramesInFlight = 2;

	/// @brief The per-region state machine (a region the declaration never touched has no entry).
	std::map<std::pair<const void*, const void*>, FRegionState> Regions;

	/// @brief The pairs the caller says it synchronizes itself (each expires after K frames).
	std::vector<FExemption> Exemptions;

	/// @brief Whether the broken-chain report was already made (say it once, not per access).
	mutable bool bChainBreakReported = false;
};

// ── implementation ─────────────────────────────────────────────────────────────────────────────────────
//
// INLINE, and therefore in this header: the generated projects list their sources explicitly, so a new
// `.cpp` would cost a project regeneration for everyone who builds this layer. The declaration side is a
// thin layer over the process-wide store (`Core/MetaData.h`), which is itself a singleton.

inline FMemoryAccessLedger::FMemoryAccessLedger(std::size_t InFramesInFlight)
	: FramesInFlight(InFramesInFlight == 0 ? 1 : InFramesInFlight)
{
}

inline void FMemoryAccessLedger::PruneRegion(FRegionState& State, std::uint64_t Frame) const
{
	// An accessor is provably complete once it is K frames old: the dispatcher waits for frame - K before it
	// opens a frame, so nothing of that frame is still running. Keeping it would only cost time and memory.
	// (Everything from the CURRENT frame stays, which is what keeps same-frame order intact.)
	const auto TooOld = [this, Frame](const FAccessor& Accessor)
	{
		return Frame >= Accessor.Frame && (Frame - Accessor.Frame) >= FramesInFlight;
	};

	State.ReadersSince.erase(
		std::remove_if(State.ReadersSince.begin(), State.ReadersSince.end(), TooOld),
		State.ReadersSince.end());

	if (State.bHasWriter && TooOld(State.Writer))
	{
		// The writer aged out. The READERS that followed it do not necessarily: a recent reader still has to
		// be ordered against whatever writes the region next.
		State.bHasWriter = false;
	}
}

inline void FMemoryAccessLedger::PruneExemptions(std::uint64_t Frame)
{
	// An exemption names two keys of one frame; once that frame is K old, both are complete and the exemption
	// can never matter again -- dropping it is what keeps this table from growing with the frame count.
	Exemptions.erase(
		std::remove_if(Exemptions.begin(), Exemptions.end(),
			[this, Frame](const FExemption& Exemption)
			{
				return Frame >= Exemption.Frame && (Frame - Exemption.Frame) >= FramesInFlight;
			}),
		Exemptions.end());
}

inline void FMemoryAccessLedger::Exempt(const void* Region, FTaskKey From, FTaskKey To, std::uint64_t Frame, const void* Instance)
{
	Exemptions.push_back(FExemption{ Region, Instance, From, To, Frame });
}

inline bool FMemoryAccessLedger::IsExempt(const void* Region, const void* Instance, FTaskKey From, FTaskKey To) const
{
	return std::any_of(Exemptions.begin(), Exemptions.end(),
		[Region, Instance, From, To](const FExemption& Exemption)
		{
			return Exemption.Region == Region && Exemption.Instance == Instance
				&& Exemption.From == From && Exemption.To == To;
		});
}

inline void FMemoryAccessLedger::ReportChainBreak(const void* Region) const
{
	if (bChainBreakReported)
	{
		return;
	}
	bChainBreakReported = true;
	std::fprintf(stderr, "[access] ERROR: an exemption breaks the writer chain on region %p -- writes to it "
		"can now race each other; exempt only (writer, reader) pairs\n", Region);
	std::fflush(stderr);
}

inline void FMemoryAccessLedger::ApplyAccess(FTaskEdges& OutResult, FTaskKey Key, std::uint64_t Frame,
	const FMemoryAccess& Access)
{
	const auto AddPredecessor = [&OutResult, Key](FTaskKey Candidate)
	{
		// An item can never be its own predecessor: a node cannot wait for itself. That also makes a DIAMOND
		// in a declaration tree harmless (the same access reached twice would otherwise name the item's own
		// key on the second pass).
		if (Candidate == Key)
		{
			return;
		}
		if (std::find(OutResult.Predecessors.begin(), OutResult.Predecessors.end(), Candidate)
			== OutResult.Predecessors.end())
		{
			OutResult.Predecessors.push_back(Candidate);
		}
	};

	FRegionState& State = Regions[{ Access.Region, Access.Instance }];
	PruneRegion(State, Frame);

	const bool bWrites = Access.Mode == EMemoryAccess::Write;

	// write -> read, and write -> write. (Naming ONE writer is enough: writers are chained.)
	if (State.bHasWriter)
	{
		if (IsExempt(Access.Region, Access.Instance, State.Writer.Key, Key))
		{
			if (bWrites)
			{
				ReportChainBreak(Access.Region);   // a WAW exemption: the chain no longer holds
			}
		}
		else
		{
			AddPredecessor(State.Writer.Key);
		}
	}

	if (bWrites)
	{
		// read -> write: a write must wait for whoever was reading.
		for (const FAccessor& Reader : State.ReadersSince)
		{
			if (IsExempt(Access.Region, Access.Instance, Reader.Key, Key))
			{
				ReportChainBreak(Access.Region);   // a WAR exemption: same problem
				continue;
			}
			AddPredecessor(Reader.Key);
		}
		State.bHasWriter = true;
		State.Writer = FAccessor{ Key, Frame };
		State.ReadersSince.clear();
	}
	else
	{
		State.ReadersSince.push_back(FAccessor{ Key, Frame });
	}
}

inline std::size_t FMemoryAccessLedger::Count() const noexcept
{
	std::size_t Count = 0;
	for (const auto& Region : Regions)
	{
		Count += (Region.second.bHasWriter ? 1 : 0) + Region.second.ReadersSince.size();
	}
	return Count;
}
}
}

