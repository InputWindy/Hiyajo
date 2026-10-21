/// @file
/// @brief The RECORDING protocol: a buffer records node TYPES (each one a static key), and a submit says what
///        they run on and folds the frame in.
///
/// Nothing in this header knows what MEMORY a node touches, what a DECLARATION is, or that a ledger exists; it
/// also knows no graph, no pool and no frame -- the two pieces that DO are `TTaskDispatcher` / `TTaskSystem`,
/// and they live one layer up (`Core/Task/TaskDispatch.h`). What is here:
///
/// | piece | owns |
/// |---|---|
/// | `FTaskBuffer` | the RECORDING: which node types, in which order (frame-free, so it is cacheable) |
/// | `FTaskSupply` | what each recorded node RUNS ON: one instance and its contexts, per submit |
/// | `FTaskSupplies` | a CALLER-OWNED list of those, for a count only the data knows |
///
/// ## The one hole left for the declaration layer
///
/// `FTaskBuffer::Record<T>()` is a pure forwarding to `T`'s static interface (`CRecordable`): the stable key of
/// an occurrence, the TYPE token a supply is matched against, and a thunk that derives the node's edges given
/// the layer's own USER object. That `void* User` is the seam -- the protocol carries it, never looks inside
/// it, and the declaration layer is what knows it is a ledger. Everything above this line (what a claim is,
/// how a claim is observed, what a claim is worth) lives in `Core/Task/TaskBinding.h`.
#pragma once


#include <Core/Fatal.h>
#include <Core/Task/TaskBuilder.h>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{
namespace Core
{

/// @brief The slot stamp that means "this recording was not made for a particular slot" (the default).
///
/// A recording rebuilt every frame captures *this frame's* supplies, so it is slot-agnostic and needs no stamp.
/// A recording that is CACHED per slot captures one slot's supplies and must say so (`FTaskBuffer::RecordedFor`),
/// which is what lets `TTaskSystem::Submit` catch "submitted one frame early".
inline constexpr std::uint64_t kAnySlot = ~static_cast<std::uint64_t>(0);

/// @brief What a RECORDABLE type promises a recording -- the ONE hole the declaration layer fills.
///
/// A recording stores three things per node, and all three come from the type it names:
///
///   * `StaticKey(Position)` -- the STATIC half of the key (the instance and the frame are the submit's half,
///     see `CombineKey`);
///   * `Type()` -- an opaque token that pairs a recorded node with the supply meant for it;
///   * `Edges(User, Key, Frame, Instance)` -- the predecessors, derived from whatever the type declared.
///
/// The `User` is the layer's own object, carried as `void*` and never inspected here: the protocol's job is to
/// hand it back to the same type that asked for it.
/// @tparam T The candidate (a binding, in the declaration layer).
template <typename T>
concept CRecordable = requires (void* User, FTaskKey Key, std::uint64_t Frame, const void* Instance,
	std::uint64_t Sub)
{
	{ T::StaticKey(Sub) } -> std::same_as<FTaskKey>;
	{ T::Type() } -> std::same_as<const void*>;
	{ T::Edges(User, Key, Frame, Instance) } -> std::same_as<FTaskEdges>;
};

/// @brief ONE recorded node: its STATIC key half, its TYPE, and the two recipes a submit needs.
///
/// Function pointers, not a type: a recording is data (it can be copied, appended and cached), and the type it
/// names stopped mattering the moment `Record` was called. That is also why nothing here is a `void*` policy --
/// the pointer is a thunk the compiler generated for one type, not a runtime hook.
///
/// Note what is NOT here: the instance and the frame. Those are the submit's half of the key (`CombineKey`),
/// which is why one recording can be submitted in any frame, on any instance.
struct FRecord
{
	/// @brief The STATIC half of its key (`T::StaticKey(Occurrence)`): the node kind, at its position.
	FTaskKey StaticKey = INDEX_NONE;

	/// @brief Its TYPE (`T::Type()`): what a submit matches a supply against.
	const void* Type = nullptr;

	/// @brief How to recompute the STATIC half for another position (`Append` renumbers, so two recordings
	///        merged into one cannot share a key).
	FTaskKey (*StaticKeyOf)(std::uint64_t Sub) = nullptr;

	/// @brief How to derive its edges -- `T::Edges`, bound to the layer's user object at submit.
	FTaskEdges (*Edges)(void* User, FTaskKey Key, std::uint64_t Frame, const void* Instance) = nullptr;
};

/// @brief One supply, erased: what a run of recorded nodes of ONE type runs on.
struct FTaskSupply
{
	/// @brief The recorded node TYPE it is meant for (see `CSupplyEntry::Type`).
	const void* Type = nullptr;

	/// @brief The entry itself (it must outlive the submit call).
	const void* Args = nullptr;

	/// @brief How many nodes of that type it can supply.
	std::size_t Capacity = 1;

	/// @brief Builds the n-th node it describes (and reports the instance it runs on).
	FTaskDesc (*Apply)(const void* Args, std::size_t Occurrence, const void*& Instance) = nullptr;
};

/// @brief What a SUPPLY ENTRY promises: a type, a capacity, and a way to build one node of it.
///
/// Duck-typed on purpose, and it is the other half of the seam: `TTaskBatch` (the declaration layer) is what
/// actually satisfies it, and it is the only thing that knows how a node's body is built.
///
/// There is ONE matching rule and it needs nothing more than this: a supply serves nodes of ITS type, in
/// recorded order, until its capacity runs out. A "single node" entry is capacity 1 -- not a second kind.
/// @tparam T The candidate entry type.
template <typename T>
concept CSupplyEntry = requires (const T& Entry, std::size_t Occurrence, const void*& Instance)
{
	{ T::Type() } -> std::same_as<const void*>;
	{ Entry.Capacity() } -> std::convertible_to<std::size_t>;
	{ Entry.Apply(Occurrence, Instance) } -> std::same_as<FTaskDesc>;
};

/// @brief Applies an erased supply (the thunk `MakeSupply` fills in).
/// @tparam TEntry The supply type.
/// @param Args The supply (cast back to what it is).
/// @param Occurrence Which node of its type (its index among the nodes this supply serves).
/// @param Instance Filled with the instance token.
/// @return The node.
template <typename TEntry>
[[nodiscard]] FTaskDesc ApplySupply(const void* Args, std::size_t Occurrence, const void*& Instance)
{
	return static_cast<const TEntry*>(Args)->Apply(Occurrence, Instance);
}

/// @brief Erases one supply (the one place its type is known).
/// @tparam TEntry The supply type.
/// @param Entry The supply (it must outlive the submit that uses it).
/// @return Its erased view.
template <typename TEntry>
[[nodiscard]] FTaskSupply MakeSupply(const TEntry& Entry)
{
	return FTaskSupply{ TEntry::Type(), &Entry, Entry.Capacity(), &ApplySupply<TEntry> };
}

/// @brief A LIST of supplies the CALLER owns -- for a recording whose node count (and whose mix of types) only
///        the DATA knows.
///
///     FTaskSupplies Supplies;
///     for (int Index = 0; Index < Count; ++Index) { Supplies.Add(TTaskBatch<FBinding>{ Lights[Index], Dt }); }
///     System.Submit(Buffer, Supplies);
///
/// It exists because a supply entry is TYPED and a submit list may not be: the entry is copied into this list
/// (its inline storage), so the erased views stay valid for as long as the list does. `Clear` starts a new one,
/// which is what a per-frame list does.
class FTaskSupplies
{
public:
	/// @brief The largest supply entry this list accepts (checked where it is stored).
	static constexpr std::size_t kInlineBytes = 64;

	/// @brief Drops every supply.
	void Clear() noexcept { Entries.clear(); }

	/// @brief How many supplies the list holds.
	/// @return The supply count.
	[[nodiscard]] std::size_t Count() const noexcept { return Entries.size(); }

	/// @brief The n-th supply, in the order it was added.
	/// @param Index Which one.
	/// @return Its erased view.
	[[nodiscard]] const FTaskSupply& operator[](std::size_t Index) const noexcept
	{
		return Entries[Index].Supply;
	}

	/// @brief Adds one supply BY VALUE (an entry is a pointer plus its context pointers).
	/// @tparam TEntry The entry type (`TTaskBatch`, in the declaration layer).
	/// @param Entry The entry (the caller's object only has to live for this call).
	template <CSupplyEntry TEntry>
	void Add(const TEntry& Entry)
	{
		static_assert(std::is_trivially_destructible_v<TEntry>,
			"a supply entry must be trivially destructible: the list stores it in place");
		static_assert(sizeof(TEntry) <= kInlineBytes,
			"a supply entry is larger than the list's inline storage");
		FEntry Stored;
		::new (static_cast<void*>(Stored.Bytes.data())) TEntry(Entry);   // the entry's own copy constructor
		Entries.push_back(std::move(Stored));
		// The view points at the LIST's copy, not at the local slot (a deque keeps element addresses).
		FEntry& Slot = Entries.back();
		Slot.Supply = MakeSupply(*reinterpret_cast<const TEntry*>(Slot.Bytes.data()));
	}

private:
	/// @brief One stored entry: its bytes, and the erased view of them.
	struct FEntry
	{
		/// @brief The entry, byte for byte (`Supply.Args` points here).
		std::array<std::byte, kInlineBytes> Bytes{};

		/// @brief The erased view (built once, at `Add`).
		FTaskSupply Supply{};
	};

	/// @brief The entries (a deque: element addresses survive growth, which the views rely on).
	std::deque<FEntry> Entries;
};

/// @brief The dispatcher is a template (its USER object is the declaration layer's) and `FTaskBuffer` is what it
///        submits; declared here so the buffer can befriend it without pulling the whole template in.
/// @tparam TUser The layer's object the derivation thunks are handed.
template <typename TUser>
class TTaskDispatcher;

/// @brief A PURE RECORDER of one frame of nodes -- Vulkan's command buffer, and deliberately nothing more.
///
///     FTaskBuffer Frame;                       // a recorder: no graph, no clock, no shared state
///
///     Frame.Begin();                            // vkBeginCommandBuffer
///     Frame.Record<FBinding>(2);                 // vkCmd*        (types and order only)
///     Frame.WaitFor(LastFramesKey);              // a shared edge  (a FULL key: a past frame)
///     Frame.End();                               // vkEndCommandBuffer
///
///     Dispatch.Submit(Frame, TTaskBatch<FBinding>{ World, Delta });   // vkQueueSubmit
///
/// ## Recording is PURE, and that is what the three properties rest on
///
/// A recording keeps only the STABLE half of each node's identity plus the three recipes `CRecordable` names;
/// the FRAME, the SUPPLIES and the DERIVED EDGES arrive at `Submit`. Nothing is written to the graph or to any
/// other recorder while recording -- so:
///
///   * **parallel recording**: two recorders share nothing, so N threads may record N frames at once;
///   * **cross-frame reuse**: the structure of a frame is usually the same as the last one, so a recorder can
///     record once and be submitted every frame (a per-slot recorder is exactly Vulkan's per-slot command
///     buffer -- keep one per frame-in-flight and record it only when the structure changes);
///   * **secondary recorders**: `Append` moves another recorder's nodes into this one, in order, which is
///     `vkCmdExecuteCommands` -- record a chunk wherever (and however many) and execute it from a primary.
///
/// ## But submission is NOT free of order
///
/// `Submit` derives and submits node by node, and the ORDER of the recorded nodes IS the order the derivation
/// sees. That (plus one dispatcher per graph) is the one serialization point -- record in parallel, submit in
/// one place.
class FTaskBuffer
{
public:
	/// @brief One recording, empty and closed. Recording needs nothing but this object.
	FTaskBuffer() = default;

	/// @brief Starts a new recording, discarding what this recorder held.
	///
	/// A discarded recording is REPORTED when losing it would surprise: one that was still open (its nodes were
	/// never closed), and one that was closed but never submitted even once (its nodes never ran).
	void Begin()
	{
		if (bOpen)
		{
			ReportError("FTaskBuffer::Begin: the previous recording was never ended -- it is dropped");
		}
		else if (!Records.empty() && Submits == 0)
		{
			ReportError("FTaskBuffer::Begin: the previous recording was never submitted -- its nodes never ran");
		}
		Records.clear();
		Occurrences.clear();
		Shared.clear();
		Gates.clear();
		Submits = 0;
		bOpen = true;
	}

	/// @brief Records `Count` nodes of a TYPE and NOTHING ELSE -- TEMPLATE records.
	///
	/// A recording is STRUCTURE: which node types run, and in what order. Everything that belongs to a frame --
	/// the owner instance and the contexts (a delta time, a world, a slot's data) -- is supplied at `Submit`
	/// (`TTaskBatch`), so one recording runs on any instances, in any frame, and no instance
	/// address or context address is ever stored in it.
	///
	/// The body of this function is the whole protocol: three names of `T` and one push. A type that has no
	/// static key half (or no derivation) does not satisfy `CRecordable`, so it cannot be recorded at all.
	///
	/// `Count > 1` is the shape a PARALLEL FOR takes (a run of one type, one node per instance; `TTaskBatch`
	/// supplies them). The nodes of one type are told apart in the key by their OCCURRENCE (the `Sub` term), so
	/// nothing has to be named by hand.
	/// @tparam T The recordable type (task + owner type + shape): the node TYPE.
	/// @param Count How many nodes of it to record (1 -- the default -- is the ordinary single node).
	template <CRecordable T>
	void Record(std::size_t Count = 1)
	{
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			if (!Guard())
			{
				return;
			}
			std::size_t& Occurrence = OccurrenceOf(T::Type());
			FRecord Node;
			Node.StaticKeyOf = &T::StaticKey;
			Node.StaticKey = T::StaticKey(Occurrence++);
			Node.Type = T::Type();
			Node.Edges = &T::Edges;
			Records.push_back(std::move(Node));
		}
	}

	/// @brief Records a SHARED edge: every node of this frame waits for that key.
	///
	/// This one is a FULL key (it names a node of a PAST frame, so its frame is known -- compute it with the
	/// layer's `KeyOf`). Order does not matter inside the recording: nothing is submitted until `Submit`.
	/// @param Key The earlier key every node of this frame waits for.
	void WaitFor(FTaskKey Key)
	{
		Guard();
		Shared.push_back(Key);
	}

	/// @brief Records the frame's GATE: nothing of this frame is submitted until that key has completed.
	///
	/// Waited in `Submit` (not here), so closing a recording never blocks; an unresolved key is skipped there,
	/// like every other unresolved key.
	/// @param Key The key the frame waits for before anything of it goes in.
	void WaitBefore(FTaskKey Key)
	{
		Guard();
		Gates.push_back(Key);
	}

	/// @brief Executes ANOTHER recorder's nodes from this one, in its recorded order (`vkCmdExecuteCommands`).
	///
	/// The other recorder's nodes are MOVED in (it is left empty), so a chunk can be recorded anywhere -- on
	/// another thread, into a per-slot recorder -- and executed from the primary that is being submitted. The
	/// ORDER matters: it is the order the derivation sees (see the class comment).
	/// @param Other The recorder whose nodes to take (emptied).
	void Append(FTaskBuffer&& Other)
	{
		Guard();
		Records.insert(Records.end(),
			std::make_move_iterator(Other.Records.begin()), std::make_move_iterator(Other.Records.end()));
		Other.Records.clear();
		// What a later `Record` must not collide with: the types this recording now holds, its own and the
		// appended ones (their keys already carry their own occurrences).
		ReindexOccurrences();
	}

	/// @brief How many nodes this recording holds.
	/// @return The node count.
	[[nodiscard]] std::size_t NodeCount() const noexcept { return Records.size(); }

	/// @brief How many times this recording has been submitted (a cached recording is submitted many times).
	/// @return The submit count.
	[[nodiscard]] std::size_t SubmitCount() const noexcept { return Submits; }

	/// @brief Declares WHICH SLOT this recording was made for (`kAnySlot` -- the default -- means "any").
	///
	/// Call it before recording if the recording captures per-slot supplies and is cached per slot: it is then
	/// only submitted on frames of that slot, and `TTaskSystem::Submit` REPORTS a mismatch instead of letting a
	/// cached recording read the wrong slot's context. A recording rebuilt every frame needs nothing here.
	/// @param InSlot The slot (`TTaskSystem::Slot()` at the frame it was recorded for), or `kAnySlot`.
	void RecordedFor(std::uint64_t InSlot) { SlotStamp = InSlot; }

	/// @brief The slot this recording was made for (`kAnySlot` when unbound).
	/// @return The slot stamp.
	[[nodiscard]] std::uint64_t Slot() const noexcept { return SlotStamp; }

	/// @brief Closes the recording: recording stops here, and NOTHING is submitted by this class at all --
	///        submission belongs to `TTaskDispatcher::Submit`, which is what turns a recording into nodes.
	/// @return How many nodes the recording holds (0 when none is open).
	std::size_t End()
	{
		if (!bOpen)
		{
			return 0;
		}
		bOpen = false;
		return Records.size();
	}

private:
	/// @brief The dispatcher reads a recording through here (it is the one that submits it).
	template <typename TUser>
	friend class TTaskDispatcher;

	/// @brief Reports (once per call) a recording attempt outside an open frame, and says whether to go on.
	/// @return Whether a recording is open.
	bool Guard() const
	{
		if (!bOpen)
		{
			ReportError("FTaskBuffer: recording outside an open frame -- call Begin first");
		}
		return bOpen;
	}

	/// @brief How many nodes of each TYPE this recording holds so far -- what numbers a record's key (`Sub`), so
	///        recording one type twice records two distinguishable nodes.
	/// @param Type The type token.
	/// @return Its occurrence count (and the slot that count is stored in).
	std::size_t& OccurrenceOf(const void* Type)
	{
		for (auto& Entry : Occurrences)
		{
			if (Entry.first == Type)
			{
				return Entry.second;
			}
		}
		Occurrences.emplace_back(Type, 0);
		return Occurrences.back().second;
	}

	/// @brief Re-derives the per-type counters from what the recording now holds (after `Append`): what a later
	///        `Record` must not collide with.
	void ReindexOccurrences()
	{
		Occurrences.clear();
		for (FRecord& Node : Records)
		{
			// A record that came from another recording keeps its TYPE but gets THIS recording's occurrence:
			// two appended chunks of one type must not share a key.
			Node.StaticKey = Node.StaticKeyOf(OccurrenceOf(Node.Type));
			++OccurrenceOf(Node.Type);
		}
	}

	/// @brief The recording (reused storage: a recording allocates nothing once it has grown).
	std::vector<FRecord> Records;

	/// @brief The per-type occurrence counters of the OPEN recording (see `OccurrenceOf`).
	std::vector<std::pair<const void*, std::size_t>> Occurrences;

	/// @brief The edges EVERY node of this frame waits for (full keys: they name past frames).
	std::vector<FTaskKey> Shared;

	/// @brief What the frame waits for before anything of it is submitted.
	std::vector<FTaskKey> Gates;

	/// @brief Whether a recording is open (`Begin` ran, `End` has not).
	bool bOpen = false;

	/// @brief How many times this recording has been submitted.
	std::size_t Submits = 0;

	/// @brief The slot this recording was made for (`kAnySlot` = unbound).
	std::uint64_t SlotStamp = kAnySlot;
};
}
}

