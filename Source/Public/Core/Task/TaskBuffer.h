/// @file
/// @brief The RECORDING protocol: a buffer records node TYPES (each one a static key), a submit says what they
///        run on, and a dispatcher injects the frame.
///
/// Nothing in this header knows what MEMORY a node touches, what a DECLARATION is, or that a ledger exists.
/// The three pieces are the Vulkan shape and nothing else:
///
/// | piece | owns |
/// |---|---|
/// | `FTaskBuffer` | the RECORDING: which node types, in which order (frame-free, so it is cacheable) |
/// | `FTaskSupply` | what each recorded node RUNS ON: one instance and its contexts, per submit |
/// | `TTaskDispatcher` | the NON-STABLE factors: the frame, the derived edges, the retirement of finished frames |
///
/// ## The one hole left for the declaration layer
///
/// `FTaskBuffer::Record<T>()` is a pure forwarding to `T`'s static interface (`CRecordable`): the stable key of
/// an occurrence, the TYPE token a supply is matched against, and a thunk that derives the node's edges given
/// the layer's own USER object. That `void* User` is the seam -- the protocol carries it, never looks inside
/// it, and the declaration layer is what knows it is a ledger. Everything above this line (what a claim is,
/// how a claim is observed, what a claim is worth) lives in `Core/Task/TaskDispatch.h`.
#pragma once


#include <Core/Delegate.h>
#include <Core/Fatal.h>
#include <Core/Task/TaskBuilder.h>
#include <Core/Task/TaskGraph.h>
#include <Core/Task/ThreadPool.h>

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

/// @brief What one node must wait for: the earlier keys its declaration produced.
///
/// Empty is the ordinary answer (the node declared nothing still in flight); the dispatcher merges it with the
/// recording's own edges, so a node never has to know about the frame-wide ones.
struct FTaskEdges
{
	/// @brief The earlier keys this node waits for.
	std::vector<FTaskKey> Predecessors{};
};

/// @brief What a RECORDABLE type promises a recording -- the ONE hole the declaration layer fills.
///
/// A recording stores three recipes per node, and all three come from the type it names:
///
///   * `StableKey(Occurrence)` -- the frame-free half of the key (the frame is folded in at submit);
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
	{ T::StableKey(Sub) } -> std::same_as<FTaskKey>;
	{ T::Type() } -> std::same_as<const void*>;
	{ T::Edges(User, Key, Frame, Instance) } -> std::same_as<FTaskEdges>;
};

/// @brief ONE recorded node: its frame-free identity, its TYPE, and the two recipes a submit needs.
///
/// Function pointers, not a type: a recording is data (it can be copied, appended and cached), and the type it
/// names stopped mattering the moment `Record` was called. That is also why nothing here is a `void*` policy --
/// the pointer is a thunk the compiler generated for one type, not a runtime hook.
struct FRecord
{
	/// @brief The frame-free half of its key (`T::StableKey(Occurrence)`).
	FTaskKey StableKey = INDEX_NONE;

	/// @brief Its TYPE (`T::Type()`): what a submit matches a supply against.
	const void* Type = nullptr;

	/// @brief How to recompute the stable key for another occurrence (`Append` renumbers, so two recordings
	///        merged into one cannot share a key).
	FTaskKey (*StableKeyOf)(std::uint64_t Sub) = nullptr;

	/// @brief How to derive its edges -- `T::Edges`, bound to the layer's user object at submit.
	FTaskEdges (*Edges)(void* User, FTaskKey Key, std::uint64_t Frame, const void* Instance) = nullptr;
};

/// @brief One supply, erased: what ONE recorded node runs on.
struct FTaskSupply
{
	/// @brief The recorded node TYPE it is meant for (see `CSupplyEntry::Type`).
	const void* Type = nullptr;

	/// @brief The entry itself (it must outlive the submit call).
	const void* Args = nullptr;

	/// @brief Whether it covers MANY nodes of its type (a batch) rather than the next node in recorded order.
	bool bBatch = false;

	/// @brief How many nodes it can supply.
	std::size_t Capacity = 1;

	/// @brief Builds the node it describes.
	FTaskDesc (*Apply)(const void* Args, std::size_t Occurrence, const void*& Instance) = nullptr;
};

/// @brief What a SUPPLY ENTRY promises: a type, a shape of matching, and a way to build one node.
///
/// Duck-typed on purpose, and it is the other half of the seam: `TTaskArgs` / `TTaskBatch` (the declaration
/// layer) are what actually satisfy it, and they are the only things that know how a node's body is built.
/// @tparam T The candidate entry type.
template <typename T>
concept CSupplyEntry = requires (const T& Entry, std::size_t Occurrence, const void*& Instance)
{
	{ T::Type() } -> std::same_as<const void*>;
	{ T::bBatch } -> std::convertible_to<bool>;
	{ Entry.Capacity() } -> std::convertible_to<std::size_t>;
	{ Entry.Apply(Occurrence, Instance) } -> std::same_as<FTaskDesc>;
};

/// @brief Applies an erased supply (the thunk `MakeSupply` fills in).
/// @tparam TEntry The supply type.
/// @param Args The supply (cast back to what it is).
/// @param Occurrence Which node of its type (ignored by an aligned supply).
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
	return FTaskSupply{ TEntry::Type(), &Entry, TEntry::bBatch, Entry.Capacity(), &ApplySupply<TEntry> };
}

/// @brief A LIST of supplies the CALLER owns -- for a recording whose node count (and whose mix of types) only
///        the DATA knows.
///
///     FTaskSupplies Supplies;
///     for (int Index = 0; Index < Count; ++Index) { Supplies.Add(TTaskArgs<FBinding>{ Lights[Index], Dt }); }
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
	/// @tparam TEntry The entry type (`TTaskArgs` / `TTaskBatch`).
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
///     Dispatch.Submit(Frame, TTaskArgs<FBinding>{ World, Delta });   // vkQueueSubmit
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
	/// (`TTaskArgs` / `TTaskBatch`), so one recording runs on any instances, in any frame, and no instance
	/// address or context address is ever stored in it.
	///
	/// The body of this function is the whole protocol: three statics of `T` and one push. A type that has no
	/// stable key (or no derivation) does not satisfy `CRecordable`, so it cannot be recorded at all.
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
			Node.StableKeyOf = &T::StableKey;
			Node.StableKey = T::StableKey(Occurrence++);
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
			Node.StableKey = Node.StableKeyOf(OccurrenceOf(Node.Type));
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

/// @brief The DISPATCHER: it owns the frame the application is in, and the retirement of the frames that are
///        still in flight -- and it is what submits a recorded buffer.
///
///     TTaskDispatcher<FMemoryAccessLedger> Dispatch{ Graph, Ledger };   // once, as a member of the layer
///     FTaskBuffer Buffer;                                               // a recording: frame-free, cacheable
///
///     // every frame
///     const std::uint64_t Frame = Dispatch.Advance(HostFrame);          // the FRAME comes from the host
///     Dispatch.Submit(Buffer, TTaskArgs<FBinding>{ Owner, Delta });     // ... and is supplied here
///
/// ## What it adds to the graph
///
/// The two things the graph deliberately has none of: the FRAME (the application's absolute counter, and the
/// SLOT it occupies -- see `Slot`) and the RETIREMENT of the frames those frames leave behind.
///
/// ## Why it is a MEMBER, not a base class
///
/// The graph is composed, not inherited -- the same conclusion this repo already reached for the frame graph
/// ("the graph is a MEMBER of the frame that drives the sequence; there is no host base"), and here for one
/// more concrete reason: `FTaskGraph` has a raw `Submit(desc, preds)` and a `Wait(keys)` that a layer must NOT
/// reach, and inheriting them would hand those verbs back out through the subclass -- it would un-hide exactly
/// what this class exists to hide. Composition keeps the graph private (there is no accessor), so the only way
/// in is `Submit(Buffer, ...)`, and the only fence a layer gets is this class's `Wait()`.
///
/// ## The frame number is the HOST's
///
/// One authority, passed in (`Advance(Frame)`): a frame loop owns the counter and every layer reads it. It
/// cannot be per-clock -- a key names a node ACROSS graphs, so two layers that counted for themselves would
/// name the same node differently (one layer's "frame 7" is the other's "frame 3"), and the edge between them
/// could never be written. What IS per-layer, and therefore lives here, is the retirement of this graph's own
/// keys.
///
/// ## Frames in flight
///
/// `FramesInFlight` is how many frames may overlap: 1 (the default) retires the previous frame before opening
/// the next, which is the simplest correct policy. A larger K lets K frames be in flight at once, and then the
/// ledger's window must be at least K -- otherwise accessors are pruned while their nodes are still running,
/// and the derivation loses edges silently (the user object's problem, not this one's). It is the same K the
/// graph's phase ring uses (`r.FramesInFlight`), and taking both from one source is what keeps them in step.
/// @tparam TUser The layer's own object, handed to every derivation thunk as `void*` (never inspected here).
template <typename TUser>
class TTaskDispatcher
{
public:
	/// @brief Binds the clock to the layer's graph and to the layer's user object.
	/// @param Graph The layer's task graph (it is what a retirement waits on).
	/// @param User The object the derivation thunks are handed (the ledger, in the declaration layer).
	/// @param FramesInFlight How many frames may overlap (at least 1).
	TTaskDispatcher(FTaskGraph& Graph, TUser& User, std::size_t FramesInFlight = 1) noexcept
		: Graph(Graph)
		, User(User)
		, FramesInFlight(FramesInFlight == 0 ? 1 : FramesInFlight)
	{
	}

	/// @brief The frame that is open now (0 before the first `Advance`).
	/// @return The frame number.
	[[nodiscard]] std::uint64_t Frame() const noexcept { return CurrentFrame; }

	/// @brief The SLOT this frame occupies in the layer's per-frame arrays: `Frame % FramesInFlight`.
	///
	/// This is the half of the cache story the frame number cannot give: a layer that keeps its contexts (and
	/// its recordings, see `FTaskBuffer`) per slot indexes them with THIS, records a slot once, and lets the
	/// dispatcher submit it every time the ring comes back around -- exactly a per-slot command buffer with a
	/// per-slot context.
	/// @return The slot (0 .. FramesInFlight-1).
	[[nodiscard]] std::uint64_t Slot() const noexcept
	{
		return CurrentFrame % static_cast<std::uint64_t>(FramesInFlight);
	}

	/// @brief Fences: blocks until everything this layer submitted is quiet.
	///
	/// The ONE graph verb a layer still needs (shutdown, and a test that wants everything done). It is forwarded
	/// rather than exposed as a graph, see the class comment.
	void Wait() { Graph.Wait(); }

	/// @brief Ends every frame that is `FramesInFlight` or more back, then opens the one the HOST says is current.
	///
	/// The frame number is PASSED IN, never invented here: it is the application's frame counter (the one a
	/// frame loop owns and every layer reads), and it has to be -- a key names a node across graphs, so two
	/// layers that incremented their own counters would name the same node differently and the edge between them
	/// could not be written at all.
	///
	/// Retirement is keyed by FRAME NUMBER, not by call count: the host may step the counter by more than one
	/// (a paused stretch, a fixed-timestep loop that runs several steps per call), and what the derivation needs
	/// is still "everything of frame `F - K` is complete" -- waiting `K` CALLS back would leave a skipped frame in
	/// flight while its accessors were aged out, which is a lost edge, not a slow one.
	/// @param Frame The application's frame number, absolute and monotonic (a slot is not a frame).
	/// @return The frame that is now open (the one passed in).
	/// @note Reported when the frame does not advance: a repeated or decreasing frame would reuse keys.
	std::uint64_t Advance(std::uint64_t Frame)
	{
		if (Frame <= CurrentFrame)
		{
			ReportError("TTaskDispatcher::Advance: the frame did not advance -- its keys would be reused");
		}

		// Wait for every frame that is now K or more back -- and those waits ARE the user object's time model:
		// once they return, everything of those frames is complete, which is exactly what lets a derivation age
		// entries out by frame instead of being told to forget them.
		const std::uint64_t Width = static_cast<std::uint64_t>(FramesInFlight);
		const std::uint64_t Oldest = Frame > Width ? Frame - Width : 0;
		RetiredFrameNumber = 0;
		while (!Pending.empty() && Pending.front().Frame <= Oldest)
		{
			FPendingFrame Retiring = std::move(Pending.front());
			Pending.pop_front();
			if (!Retiring.Keys.empty())
			{
				Graph.Wait(Retiring.Keys);
			}
			RetiredFrameNumber = Retiring.Frame;
		}

		CurrentFrame = Frame;
		return CurrentFrame;
	}

	/// @brief The frame whose nodes the last `Advance` waited for (0 when nothing was retired).
	///
	/// This is what a per-slot cache needs: the frame whose nodes just completed is the one whose slot came free.
	/// @return The retired frame (0 when nothing was retired).
	[[nodiscard]] std::uint64_t RetiredFrame() const noexcept { return RetiredFrameNumber; }

	/// @brief Tracks one key of the frame being submitted, so `Advance` can retire it later.
	///        `Submit` calls this (it is the one that knows what went in).
	/// @param Key A key this frame submitted.
	void Track(FTaskKey Key)
	{
		if (Pending.empty() || Pending.back().Frame != CurrentFrame)
		{
			Pending.push_back(FPendingFrame{ CurrentFrame, {} });
		}
		Pending.back().Keys.push_back(Key);
	}

	/// @brief SUBMITS a recorded buffer at the frame that is open now -- Vulkan's `vkQueueSubmit`.
	///
	/// This is where the frame-dependent factors are INJECTED: per recorded node the key becomes the stable key
	/// with this frame folded in (`FrameKey`), the node's edges are derived THEN (the only moment the user object
	/// is touched), and its body is built from the matching supply. The description is COPIED, so the buffer
	/// survives and can be submitted again at a later frame -- which is what makes a recording cacheable.
	///
	/// Supplies are matched in this order: a BATCH of the node's type takes it first (that is what a batch
	/// declares: "every node of this type is mine"); otherwise the next ALIGNED entry, which has to be for the
	/// type the node is. Nothing is silently ignored -- too few supplies, a mismatch or an unused aligned entry
	/// are all reported.
	/// @param Buffer The recording to submit (it must be closed and non-empty).
	/// @param Supplies What the recorded nodes run on, in recorded order.
	/// @return How many nodes went in (0 when the buffer is empty, or nothing could be supplied).
	/// @note The buffer is not consumed: submitting it twice in ONE frame names the same nodes twice, which the
	///       graph refuses -- a cached buffer is for the NEXT frame.
	std::size_t Submit(FTaskBuffer& Buffer, std::span<const FTaskSupply> Supplies)
	{
		if (Buffer.bOpen)
		{
			ReportError("TTaskDispatcher::Submit: the buffer is still open -- call End first");
			return 0;
		}
		if (Buffer.Records.empty())
		{
			return 0;
		}
		if (!Buffer.Gates.empty())
		{
			Graph.Wait(Buffer.Gates);
		}

		// One cursor per supply: it is what "the next aligned entry" and "how much of this batch is left" are.
		Used.assign(Supplies.size(), 0);
		std::size_t NextAligned = 0;

		std::size_t Submitted = 0;
		for (const FRecord& Node : Buffer.Records)
		{
			FTaskDesc Desc;
			const void* Instance = nullptr;

			std::size_t Chosen = 0;
			bool bChosen = false;
			for (std::size_t Index = 0; Index < Supplies.size(); ++Index)
			{
				if (Supplies[Index].bBatch && Supplies[Index].Type == Node.Type
					&& Used[Index] < Supplies[Index].Capacity)
				{
					Chosen = Index;
					bChosen = true;
					break;
				}
			}
			if (!bChosen)
			{
				// The next supply that is not a batch and not used yet.
				while (NextAligned < Supplies.size()
					&& (Supplies[NextAligned].bBatch || Used[NextAligned] > 0))
				{
					++NextAligned;
				}
				if (NextAligned == Supplies.size())
				{
					ReportError("TTaskDispatcher::Submit: the recording has more nodes than supplies -- supply "
						"one entry per recorded node (in order) or a batch for its type");
					continue;
				}
				Chosen = NextAligned++;
				if (Supplies[Chosen].Type != Node.Type)
				{
					ReportError("TTaskDispatcher::Submit: the next supply is for another node type -- supplies "
						"must follow the recording's order");
					continue;
				}
			}

			Desc = Supplies[Chosen].Apply(Supplies[Chosen].Args, Used[Chosen]++, Instance);
			if (!Desc.Body)
			{
				ReportError("TTaskDispatcher::Submit: a batch ran out of instances -- it must supply one per "
					"recorded node of its type");
				continue;
			}

			// The frame is injected HERE, and nowhere earlier: that is why a recording has no frame in it and can
			// be cached across frames.
			const FTaskKey Key = FrameKey(Node.StableKey, CurrentFrame);

			Merged.assign(Buffer.Shared.begin(), Buffer.Shared.end());   // reuses capacity
			const FTaskEdges Edges = Node.Edges(static_cast<void*>(&User), Key, CurrentFrame, Instance);
			Merged.insert(Merged.end(), Edges.Predecessors.begin(), Edges.Predecessors.end());

			Desc.Key = Key;
			Track(Key);
			Graph.Submit(std::move(Desc), Merged);
			++Submitted;
		}

		// Nothing is silently ignored: an aligned supply that was never used means the recording has fewer
		// nodes than the caller thought.
		for (std::size_t Index = 0; Index < Supplies.size(); ++Index)
		{
			if (!Supplies[Index].bBatch && Used[Index] == 0)
			{
				ReportError("TTaskDispatcher::Submit: an aligned supply was not used -- the recording has fewer "
					"nodes than supplies (a batch takes every node of its type)");
				break;
			}
		}

		++Buffer.Submits;
		return Submitted;
	}

	/// @brief SUBMITS a recording with a list of supplies the caller owns (`FTaskSupplies`).
	/// @param Buffer The recording to submit.
	/// @param Supplies The supplies, in recorded order.
	/// @return How many nodes went in.
	std::size_t Submit(FTaskBuffer& Buffer, const FTaskSupplies& Supplies)
	{
		Flat.clear();
		Flat.reserve(Supplies.Count());
		for (std::size_t Index = 0; Index < Supplies.Count(); ++Index)
		{
			Flat.push_back(Supplies[Index]);
		}
		return Submit(Buffer, std::span<const FTaskSupply>(Flat));
	}

	/// @brief SUBMITS a recording with no supplies (a recording with no nodes, or the refusal path).
	/// @param Buffer The recording to submit.
	/// @return How many nodes went in (0).
	std::size_t Submit(FTaskBuffer& Buffer) { return Submit(Buffer, std::span<const FTaskSupply>{}); }

	/// @brief SUBMITS a recording with the supplies spelled as a pack -- the form application code uses.
	///
	///     System.Submit(Buffer, TTaskArgs<FLightSwarm>{ Light, Dt });
	///
	/// The entries are erased and taken BY REFERENCE for the duration of the call, so a temporary is fine; what
	/// must outlive the submit is the objects they point at (instances and contexts).
	/// @tparam TEntry The first supply type.
	/// @tparam TRest The rest.
	/// @param Buffer The recording to submit.
	/// @param First The first supply.
	/// @param Rest The other supplies, in recorded order.
	/// @return How many nodes went in.
	template <typename TEntry, typename... TRest>
		requires CSupplyEntry<TEntry> && (CSupplyEntry<TRest> && ...)
	std::size_t Submit(FTaskBuffer& Buffer, const TEntry& First, const TRest&... Rest)
	{
		const FTaskSupply Supplies[] = { MakeSupply(First), MakeSupply(Rest)... };
		return Submit(Buffer, std::span<const FTaskSupply>(Supplies, sizeof...(TRest) + 1));
	}

private:
	/// @brief One frame's keys, in submission order: what `Advance` waits on when the frame falls K behind.
	struct FPendingFrame
	{
		/// @brief The frame these keys belong to.
		std::uint64_t Frame = 0;

		/// @brief The keys it submitted.
		std::vector<FTaskKey> Keys;
	};

	/// @brief The layer's graph.
	FTaskGraph& Graph;

	/// @brief The layer's user object (the ledger, in the declaration layer).
	TUser& User;

	/// @brief The frames still in flight, OLDEST first (a frame leaves when it is K back).
	std::deque<FPendingFrame> Pending;

	/// @brief How many frames may overlap: the window `Advance` retires against.
	std::size_t FramesInFlight = 1;

	/// @brief The frame whose nodes the last `Advance` waited for (0 when the ring was not full yet).
	std::uint64_t RetiredFrameNumber = 0;

	/// @brief The frame that is open now.
	std::uint64_t CurrentFrame = 0;

	/// @brief Per-submit cursors into the supply list (reset every `Submit`).
	std::vector<std::size_t> Used;

	/// @brief One node's shared+own edges, reused between nodes (capacity is the point).
	std::vector<FTaskKey> Merged;

	/// @brief A flattened copy of a caller-owned supply list (reused: a submit allocates nothing once warm).
	std::vector<FTaskSupply> Flat;
};

/// @brief ONE-STOP execution environment for a layer: the graph, the clock, and the layer's own user object.
///
///     FMemoryAccessLedger Ledger{ 2 };            // the USER object (what the declarations are worth)
///     TTaskSystem<FMemoryAccessLedger> System{ Pool, Ledger, 2 };
///     System.Initialize();
///
///     // every frame (on the driver thread)
///     System.Advance(Frame);                      // waits Frame-K, advances, broadcasts OnAdvance
///     System.Submit(Buffer, TTaskArgs<FBinding>{ Owner, Delta });   // injects the frame, submits, tracks
///
/// ## What it buys over holding the pieces yourself
///
///   * **one K**: the dispatcher's window and the user object's own window are the same constructor argument,
///     so "keep them in step" stops being a rule nobody can check -- a mismatched pair cannot exist;
///   * **one place for the invariants**: advance-before-submit, wait `Frame-K`, and retire are the system's
///     verbs, not a sequence the layer has to remember across headers;
///   * **destruction order is a declaration fact**: the dispatcher holds references to the other two, so the
///     members are declared (graph, dispatcher) and die in the reverse order;
///   * **no bypass**: the graph is private, so `Submit(desc, preds)` and `Wait(keys)` are not reachable from a
///     layer; the public surface is exactly the verbs below.
///
/// ## What it owns and what it does NOT
///
/// It owns EXECUTION STATE (the frame/slot, the keys in flight). It does NOT own the layer's DATA: the
/// per-slot contexts, the recordings and the user object stay with the layer (only it knows the shapes), which
/// is why it offers `Slot()` rather than a context store, and why a recording needs `RecordedFor`.
/// @tparam TUser The layer's own object (the ledger, in the declaration layer).
template <typename TUser>
class TTaskSystem
{
public:
	/// @brief Builds the environment on a pool (which the CALLER owns, and may share between layers).
	/// @param Pool The thread pool.
	/// @param User The layer's own object (what the derivation is worth).
	/// @param FramesInFlight How many frames may overlap (at least 1); the dispatcher and the user both use it.
	explicit TTaskSystem(FThreadPool& Pool, TUser& User, std::size_t FramesInFlight = 1) noexcept
		: Frames(FramesInFlight == 0 ? 1 : FramesInFlight)
		, Graph(Pool)
		, Dispatcher(Graph, User, Frames)
	{
	}

	/// @brief Not movable, not copyable: it owns a graph, and the dispatcher points at its member's address, so
	///        it has one place in memory for its whole life (a member of the layer's instance).
	TTaskSystem(const TTaskSystem&) = delete;

	/// @brief Not copy-assignable (see the constructor).
	TTaskSystem& operator=(const TTaskSystem&) = delete;

	/// @brief Starts the graph's scheduler lane.
	/// @return Whether it came up (the graph reports why not).
	bool Initialize()
	{
		bInitialized = Graph.Initialize();
		return bInitialized;
	}

	/// @brief Opens a frame: retires what is `Frame - K` back, commits the new frame and slot, then broadcasts
	///        `OnAdvance` with what the handler needs.
	///
	/// The broadcast happens AFTER the state is committed, so a handler sees a consistent new frame. It runs on
	/// the caller's (driver) thread, synchronously -- a handler must be cheap and must NOT call `Submit`,
	/// `Advance` or `Wait` (that is reentrancy, and this class does not support it).
	/// @param Frame The application's frame number, absolute and monotonic (a slot is not a frame).
	/// @return The frame that is now open.
	std::uint64_t Advance(std::uint64_t Frame)
	{
		// A frame that does not advance would REUSE keys, so the system refuses it instead of carrying on:
		// the debugger stops here (a programmer error), and Shipping -- where the check compiles out -- still
		// gets the safe answers below (no state change, the old frame returned).
		MAHO_ENSURE_BREAK(Frame > Dispatcher.Frame(),
			"TTaskSystem::Advance: the frame must advance (frames start at 1)");
		if (Frame <= Dispatcher.Frame())
		{
			return Dispatcher.Frame();
		}

		bFrameOpen = true;
		const std::uint64_t Opened = Dispatcher.Advance(Frame);
		OnAdvance.Broadcast(Opened, Dispatcher.Slot(), Dispatcher.RetiredFrame());
		return Opened;
	}

	/// @brief Submits a recorded buffer at the frame that is open now.
	/// @param Buffer The recording to submit.
	/// @return How many nodes went in (0 when it was refused or empty).
	std::size_t Submit(FTaskBuffer& Buffer)
	{
		return CanSubmit(Buffer) ? Dispatcher.Submit(Buffer) : 0;
	}

	/// @brief Submits a recorded buffer with a caller-owned supply list.
	/// @param Buffer The recording to submit.
	/// @param Supplies The supplies, in recorded order.
	/// @return How many nodes went in.
	std::size_t Submit(FTaskBuffer& Buffer, const FTaskSupplies& Supplies)
	{
		return CanSubmit(Buffer) ? Dispatcher.Submit(Buffer, Supplies) : 0;
	}

	/// @brief Submits a recorded buffer with its supplies spelled as a pack (the application form).
	/// @tparam TEntry The first supply type.
	/// @tparam TRest The rest.
	/// @param Buffer The recording to submit.
	/// @param First The first supply.
	/// @param Rest The other supplies, in recorded order.
	/// @return How many nodes went in.
	template <typename TEntry, typename... TRest>
		requires CSupplyEntry<TEntry> && (CSupplyEntry<TRest> && ...)
	std::size_t Submit(FTaskBuffer& Buffer, const TEntry& First, const TRest&... Rest)
	{
		return CanSubmit(Buffer) ? Dispatcher.Submit(Buffer, First, Rest...) : 0;
	}

	/// @brief Fences: blocks until everything this layer submitted is quiet (shutdown, and tests).
	void Wait() { Dispatcher.Wait(); }

	/// @brief The frame that is open now (0 before the first `Advance`).
	/// @return The frame number.
	[[nodiscard]] std::uint64_t Frame() const noexcept { return Dispatcher.Frame(); }

	/// @brief The SLOT this frame occupies (`Frame % K`) -- what a layer indexes its per-slot data with.
	/// @return The slot.
	[[nodiscard]] std::uint64_t Slot() const noexcept { return Dispatcher.Slot(); }

	/// @brief How many frames may overlap (the K a layer sizes its per-slot arrays with).
	/// @return K.
	[[nodiscard]] std::size_t FramesInFlight() const noexcept { return Frames; }

	/// @brief Broadcast when a frame opens: `(Frame, Slot, RetiredFrame)`.
	///
	/// Fired every `Advance` (not only when the slot changes: with K = 1 the slot never changes), after the
	/// state is committed, on the driver thread. `RetiredFrame` is the frame whose nodes were just awaited
	/// (0 when nothing was retired yet), which is what a layer needs to invalidate a per-slot cache.
	TMulticastEvent<void(std::uint64_t Frame, std::uint64_t Slot, std::uint64_t RetiredFrame)> OnAdvance;

private:
	/// @brief The two things that would make a submission meaningless: a graph that never started (the work
	///        would be dropped), an open frame (the keys would be tracked against a slot nobody retires), and a
	///        recording made for another slot (the one mistake per-slot caching makes).
	///
	/// All of them are programmer errors -- the debugger stops -- and all of them REFUSE cheaply, so a Shipping
	/// build is safe too.
	/// @param Buffer The recording about to be submitted.
	/// @return Whether the submission may proceed.
	bool CanSubmit(FTaskBuffer& Buffer)
	{
		MAHO_ENSURE_BREAK(bInitialized, "TTaskSystem::Submit: Initialize() was never called");
		if (!bInitialized)
		{
			return false;
		}
		MAHO_ENSURE_BREAK(bFrameOpen, "TTaskSystem::Submit: no frame is open -- call Advance first");
		if (!bFrameOpen)
		{
			return false;
		}
		if (Buffer.Slot() != kAnySlot && Buffer.Slot() != Dispatcher.Slot())
		{
			ReportError("TTaskSystem::Submit: the buffer was recorded for another slot -- a per-slot recording "
				"may only be submitted on its own frames");
			return false;
		}
		return true;
	}

	/// @brief How many frames may overlap: ONE number, used by the user object (ageing) and the dispatcher
	///        (waiting), declared first so both members can be built with it.
	std::size_t Frames = 1;

	/// @brief Whether `Initialize` came up (a submission before that would be dropped by the pool).
	bool bInitialized = false;

	/// @brief Whether a frame is open (`Advance` ran and the system is still alive for it).
	bool bFrameOpen = false;

	/// @brief The graph -- declared after `Frames` (which the dispatcher is built with) so that it outlives it;
	///        the dispatcher is declared LAST because it points into the graph.
	FTaskGraph Graph;

	/// @brief The dispatcher: it holds references to the graph, so it must die first (declared last).
	TTaskDispatcher<TUser> Dispatcher;
};

}
}
