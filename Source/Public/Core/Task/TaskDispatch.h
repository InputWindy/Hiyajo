/// @file
/// @brief The SUBMIT protocol: the dispatcher (frame + derived edges + retirement) and the one-stop system
///        around it, both generic in the layer's own USER object.
///
/// This is the layer above the recording (`Core/Task/TaskBuffer.h`) and below a declaration
/// (`Core/Task/TaskBinding.h`). It knows a graph, a frame and supplies -- and it knows that SOME object derives
/// each node's edges -- but it never looks inside that object: `TUser` is handed back to the type that asked for
/// it as `void*`.
#pragma once


#include <Core/Delegate.h>
#include <Core/Fatal.h>
#include <Core/Task/TaskBuffer.h>
#include <Core/Task/TaskGraph.h>
#include <Core/Task/ThreadPool.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace Maho
{
namespace Core
{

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
/// user object's own window must be at least K -- otherwise accessors are pruned while their nodes are still
/// running, and the derivation loses edges silently (the user object's problem, not this one's). It is the same
/// K the graph's phase ring uses (`r.FramesInFlight`), and taking both from one source keeps them in step.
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
	/// This is where the frame-dependent factors are INJECTED: per recorded node the key is composed with
	/// `CombineKey` (the recording's static half, the supplied instance, this frame), the node's edges are derived
	/// THEN (the only moment the user object is touched), and its body is built from the matching supply. The
	/// description is COPIED, so the buffer survives and can be submitted again at a later frame -- which is what
	/// makes a recording cacheable.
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

			// The key is composed HERE, from the two sources and nowhere else: the recording's STATIC half, and the
			// two things only a submit knows (which object, which frame). That is why a recording has no frame and
			// no instance in it -- and why it can be cached and replayed on other objects.
			const FTaskKey Key = CombineKey(Node.StaticKey, Instance, CurrentFrame);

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
///   * **destruction order is a declaration fact**: the dispatcher holds references to the graph, so the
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
	/// @brief The three things that would make a submission meaningless: a graph that never started (the work
	///        would be dropped), no open frame (the keys would be tracked against a slot nobody retires), and a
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
