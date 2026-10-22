/// @file
/// @brief The DECLARATION layer, and the BASE CAPABILITY everything above it stands on: a STATIC access
///        declaration anchored to one CALLABLE, plus the supplies that bind a node kind to real instances.
///
/// This is the top of the layers -- recording (`Core/Task/TaskBuffer.h`, what a node IS) and submitting
/// (`Core/Task/TaskDispatch.h`, the frame and the edges) are below it, neither knowing memory exists. What is
/// added here is the claim/verdict pair:
///
///   * **the claim** -- a `TTypeList` of `(region, mode)` pairs written next to the implementation
///     (`MAHO_DECLARE_FUNCTION_BINDING`). It is the ONLY source of the graph's edges: an edge can come from
///     nowhere else, which is why a declaration has to be complete;
///   * **the verdict** -- a Debug-only observation of what the closure actually touched, compared with the claim
///     -- not built yet (design D29): the closure runs the callable and nothing else.
///
/// ## The one declaration syntax (settled)
///
/// A free function, a member function and a task shape are the SAME thing here: a static declaration anchored to
/// a callee. The pointer supplies two more facts (its class is the OWNER, its parameters are the CONTEXTS), and
/// nothing else: what a node touches is `MAHO_MEMORY_ACCESS_*`, never the callable.
///
///     MAHO_DECLARE_FUNCTION_BINDING(FLightSwarm,                        // <- the node kind's name
///         static_cast<void (FLight::*)(float)>(&FLight::Swarm),          // <- the anchor (pins the overload)
///         MAHO_MEMORY_ACCESS_WRITE(FLight::Position),
///         MAHO_MEMORY_ACCESS_READ(FLight::Velocity));
///
/// Everything else in this folder consumes that pair and adds one thing each: a recording names it
/// (`Record<T>`), a supply instances it (`TTaskBatch<T>`), a dispatcher frames it, a ledger derives from it.
/// Nothing above it may invent an edge of its own -- which is what makes this the base rather than a helper.
///
/// The three steps, when a layer drives a node by hand:
///
///     using FBinding = FLightSwarm;                                  // this node kind
///
///     const FTaskKey Key = FBinding::KeyOf(&Light, Frame);            // (1) the key
///     const FTaskEdges Edges = FBinding::Derive(Ledger, Key, Frame, &Light);   // (2) the edges
///     Graph.Submit(FBinding::Node(Key, Light, Dt), Edges.Predecessors);        // (3) the closure
///
/// (A recorder does the same three steps, but splits them: the static half of the key at record time, the frame,
/// the edges and the supplies at submit -- see `FTaskBuffer`.)
///
/// ## What the binding does NOT decide
///
///   * **what a node IS**. `KeyOf` is a REFERENCE policy: whether two instances of this owner type, or two
///     positions in a recording, are one node or two is the CALLER's answer, and a caller with other rules
///     computes its own key -- the graph only ever sees the number.
///   * **who owns the contexts**. `Node` captures the owner and the contexts BY REFERENCE: they must outlive the
///     graph's fence, exactly like any other closure handed to `FTaskGraph`.
///   * **when a generation turns**. The ledger ages itself by the frame every `Record` carries, and the
///     dispatcher is what opens a frame: nothing here owns a clock.
///   * **where a node is submitted**. There is no `Submit` here on purpose: the caller already holds its
///     dispatcher.
#pragma once


#include <Core/Task/AccessDerivation.h>
#include <Core/Task/Declaration.h>
#include <Core/Task/Region.h>
#include <Core/Task/Task.h>
#include <Core/Task/TaskDeclaration.h>
#include <Core/Task/TaskDispatch.h>

#include <concepts>
#include <cstdint>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Maho
{
namespace Core
{

/// @brief The context POINTERS of a shape (`void(float)` -> `std::tuple<float*>`): what a supply carries, so a
///        context is never copied and never captured by a recording.
/// @tparam TSignature The shape's signature.
template <typename TSignature>
struct TContextPointers;

/// @brief The one case there is: a signature of N parameters.
/// @tparam TArgs The shape's parameters.
template <typename... TArgs>
struct TContextPointers<void(TArgs...)>
{
	/// @brief The context pointers, in the shape's order.
	using FType = std::tuple<std::remove_reference_t<TArgs>*...>;
};

/// @brief The OWNER and SIGNATURE a callable's type implies -- the two things a node kind needs beyond its
///        access declaration, read off the pointer so nothing has to be written twice.
///
/// Two shapes, and the second is what makes "a member function is a node, a free function is a declaration"
/// fall out of the type system instead of out of a rule:
///
///   * `void (*)(A...)`  -> owner `void` (there is no instance to run it on);
///   * `void (C::*)(A...)` -> owner `C`.
/// @tparam TPointer The callable's pointer type.
template <typename TPointer>
struct TFunctionPointer;

/// @brief A FREE function: no owner.
/// @tparam TReturn Its return type (must be `void`).
/// @tparam TArgs Its contexts, in order.
template <typename TReturn, typename... TArgs>
struct TFunctionPointer<TReturn (*)(TArgs...)>
{
	/// @brief No owner: a free function can be DECLARED, but not run as a node.
	using FOwner = void;

	/// @brief Its signature (what a supply checks its contexts against).
	using FSignature = TReturn(TArgs...);
};

/// @brief A MEMBER function: its class is the owner.
/// @tparam TOwner The class the member belongs to.
/// @tparam TReturn Its return type (must be `void`).
/// @tparam TArgs Its contexts, in order.
template <typename TOwner, typename TReturn, typename... TArgs>
struct TFunctionPointer<TReturn (TOwner::*)(TArgs...)>
{
	/// @brief The class the member belongs to -- what a supply hands over as one object.
	using FOwner = TOwner;

	/// @brief Its signature (what a supply checks its contexts against).
	using FSignature = TReturn(TArgs...);
};

/// @brief A const MEMBER function is the same node kind as the non-const one (the owner is handed as a mutable
///        object either way, so the declaration does not have to care).
/// @tparam TOwner The class the member belongs to.
/// @tparam TReturn Its return type (must be `void`).
/// @tparam TArgs Its contexts, in order.
template <typename TOwner, typename TReturn, typename... TArgs>
struct TFunctionPointer<TReturn (TOwner::*)(TArgs...) const> : TFunctionPointer<TReturn (TOwner::*)(TArgs...)>
{
};

/// @brief The ANCHOR: a STATIC access declaration attached to one callable.
///
///     MAHO_DECLARE_FUNCTION_BINDING(FLightSwarm, static_cast<void (FLight::*)(float)>(&FLight::Swarm),
///         MAHO_MEMORY_ACCESS_WRITE(FLight::Position),
///         MAHO_MEMORY_ACCESS_READ(FLight::Velocity));
///
/// ## What it is, and what it is NOT
///
/// The METADATA is the star: a `TagName` and a `List` of `(region, mode)` pairs, which is the ONLY source of the
/// graph's edges (an edge can come from nowhere else -- that is why a declaration must be complete). The callable
/// is an ANCHOR, and it contributes exactly two more things, both read off its pointer type: the OWNER (a member
/// function's class) and the SIGNATURE (its parameters, i.e. the contexts a run is handed). It does not decide
/// what is touched: `MAHO_MEMORY_ACCESS_*` does.
///
/// A free function has no owner, so `bNode` is false: it can be INCLUDED by a node kind (`MAHO_ACCESS_INCLUDE`)
/// and it still cannot be recorded -- there is no instance for a per-instance region to be ordered against.
///
/// ## The identity token
///
/// `Type()` is the address of THIS declaration's metadata row (`TagName`), not a spelling of the C++ type: two
/// member functions with the same signature are the same type but two node kinds, and a token keyed by the row
/// cannot confuse them.
/// @tparam TFunction The callable (a function or member-function pointer).
/// @tparam TAccesses The access declaration it carries (`List`, `TagName`, `bFiled`).
template <auto TFunction, typename TAccesses>
	requires CAccessDeclaration<TAccesses>
class TFunctionBinding
{
public:
	/// @brief The callable's pointer type (what `TFunctionPointer` reads the owner and signature off).
	using FPointer = decltype(TFunction);

	/// @brief The owner type, or `void` for a free function.
	using FOwner = typename TFunctionPointer<FPointer>::FOwner;

	/// @brief The signature (`void(A...)`): the contexts a run is handed.
	using FSignature = typename TFunctionPointer<FPointer>::FSignature;

	/// @brief The context POINTERS the signature takes (what a supply carries).
	using FContexts = typename TContextPointers<FSignature>::FType;

	/// @brief The access declaration it carries (`List` / `TagName`) -- what a dump reads.
	using FAccesses = TAccesses;

	/// @brief Its access LIST, exposed so a binding can be INCLUDED like a declaration:
	///        `MAHO_ACCESS_INCLUDE(FLightSwarm)` means "this node touches what that node touches".
	using List = typename TAccesses::List;

	/// @brief The declaration's readable name, and the key its metadata rows are filed under.
	inline static const std::string_view TagName = TAccesses::TagName;

	/// @brief The callable itself (what `Node` runs; a declaration-only anchor when there is no owner).
	static constexpr FPointer FFunction = TFunction;

	/// @brief Whether this anchor can be a NODE: only a member function has an instance to run on.
	static constexpr bool bNode = !std::is_same_v<FOwner, void>;

	/// @brief The TYPE token: the address of this declaration's own metadata row.
	///
	/// A row, not a type spelling: `TagName` is unique per declaration, while two member functions with the same
	/// signature share a C++ type. Process-unique (the store is one object per process), so a declaration made in
	/// one module names the same node kind in another.
	/// @return The token (never dereferenced, only compared).
	[[nodiscard]] static const void* TypeToken() noexcept
	{
		return ::Maho::Core::DeclarationToken<TFunctionBinding<TFunction, TAccesses>>();
	}

	/// @brief The STATIC half of a node's key: which node KIND, at which POSITION in the recording.
	///
	/// Frame-free and INSTANCE-free, which is what makes a recording reusable: the same recorded frame can be
	/// submitted in any frame, on any instance. `CombineKey` puts it together with the other two terms.
	/// @param Sub The POSITION: which node of this kind the recording means (its occurrence, in recorded order).
	/// @return The static half.
	[[nodiscard]] static FTaskKey StaticKey(std::uint64_t Sub = 0) noexcept
	{
		FTaskKey Key = 0xcbf29ce484222325ull;
		MixKey(Key, reinterpret_cast<std::uintptr_t>(TypeToken()));
		MixKey(Key, Sub);
		return Key;
	}

	/// @brief The reference KEY policy, for a caller driving a node BY HAND: the static half, the instance it
	///        runs on, and the frame -- composed exactly as a submit composes them (`CombineKey`).
	///
	/// A cross-frame edge is written by NAMING a node's key, and the layer writing it may be another layer or
	/// another module, so every term has to be one it can recompute -- the instance being the OBJECT is exactly
	/// that ("recompute" means "hold the object").
	/// @param Instance The object the node runs on.
	/// @param Frame The caller's absolute frame number.
	/// @param Sub The POSITION (which node of this kind; a hand-driven node is usually the only one).
	/// @return The key.
	[[nodiscard]] static FTaskKey KeyOf(const void* Instance, std::uint64_t Frame,
		std::uint64_t Sub = 0) noexcept
	{
		return CombineKey(StaticKey(Sub), Instance, Frame);
	}

	/// @brief Derives this node kind's predecessors from ITS OWN declaration.
	///
	/// The declaration is the only source of edges, which is why the ledger is fed with it here and nowhere else.
	/// @param Ledger The ledger the caller owns and drives.
	/// @param Key The key being submitted (see `KeyOf`).
	/// @param Frame The frame that key belongs to.
	/// @param Instances Which copy of each region this node touches.
	/// @return The earlier keys this node must wait for.
	[[nodiscard]] static FTaskEdges Derive(FMemoryAccessLedger& Ledger, FTaskKey Key,
		std::uint64_t Frame, const FInstanceSet& Instances)
	{
		return Ledger.Record<TAccesses>(Key, Frame, Instances);
	}

	/// @brief The same, for the ordinary case: one object is the instance of every per-instance region.
	/// @param Ledger The ledger.
	/// @param Key The key being submitted.
	/// @param Frame The frame that key belongs to.
	/// @param Instance The object the node runs on (null: a region with one copy in total).
	/// @return The earlier keys this node must wait for.
	[[nodiscard]] static FTaskEdges Derive(FMemoryAccessLedger& Ledger, FTaskKey Key,
		std::uint64_t Frame, const void* Instance)
	{
		FInstanceSet Instances;
		Instances.Reset(Instance);
		return Derive(Ledger, Key, Frame, Instances);
	}

	/// @brief Builds the node: the closure the graph runs, under this key, on this owner, through this callable.
	///
	/// The closure captures the owner and the contexts BY REFERENCE (they belong to the caller), and it runs the
	/// declared callable -- so `Node` can only be instantiated for contexts the signature accepts.
	/// @tparam TOwnerRef The owner's reference type (deduced; `FOwner` by the time it compiles).
	/// @tparam TArgs The contexts of this run (deduced; must match the signature exactly).
	/// @param Key The key this node is submitted under (see `KeyOf`).
	/// @param Owner The owner instance to run it on.
	/// @param Args The contexts of this run.
	/// @return The description the graph consumes.
	template <typename TOwnerRef, typename... TArgs>
		requires (bNode && std::is_same_v<std::remove_cvref_t<TOwnerRef>, FOwner>
			&& std::is_same_v<std::tuple<TArgs*...>, FContexts>)
	[[nodiscard]] static FTaskDesc Node(FTaskKey Key, TOwnerRef& Owner, TArgs&... Args)
	{
		FTaskDesc Out;
		Out.Key = Key;
#if MAHO_DO_CHECK
		// The DECLARATION's own name: what a dump or a stall report calls this node.
		Out.DebugKey = TAccesses::TagName;
#endif
		// By reference, both: the contexts belong to the caller. A pack capture, so a signature of any arity
		// forwards to the one call the declaration pinned.
		Out.Body = [&Owner, &Args...]() { (Owner.*FFunction)(Args...); };
		return Out;
	}

	/// @brief Fills which COPY of each region this node touches: the object (default) plus every `Element`
	///        access's element, found in the contexts BY TYPE.
	///
	/// This is the whole machinery `EMemoryGranularity::Element` needs, and it is compile-time: the element type
	/// came from the region's `FValue` (`TAccess::FElement`), and the context tuple is addressed by type, so the
	/// compiler picks the parameter. Two contexts of that type would leave the copy ambiguous -- reported here
	/// rather than guessed.
	/// @tparam TContexts The context-pointer tuple (`std::tuple<TArgs*...>`).
	/// @param Owner The object the node runs on.
	/// @param Contexts The contexts of this run.
	/// @param Out The set to fill (its default is set here).
	template <typename TContexts>
	static void FillInstances(const void* Owner, const TContexts& Contexts, FInstanceSet& Out)
	{
		Out.Reset(Owner);
		FillList(typename TAccesses::List{}, Contexts, Out);
	}

private:
	/// @brief Walks the declaration's type list: one `AddElementInstance` per access, at compile time.
	/// @tparam TAccessTypes The declared access types.
	/// @tparam TContexts The context-pointer tuple.
	/// @param Contexts The contexts of this run.
	/// @param Out The set to fill.
	template <typename... TAccessTypes, typename TContexts>
	static void FillList(TTypeList<TAccessTypes...>, const TContexts& Contexts, FInstanceSet& Out)
	{
		(AddElementInstance<TAccessTypes>(Contexts, Out), ...);
	}

	/// @brief Adds one `Element` access's copy (an `Object` access adds nothing: its instance is the owner).
	/// @tparam TAccessType The declared access.
	/// @tparam TCtx The context-pointer types.
	/// @param Contexts The contexts of this run.
	/// @param Out The set to fill.
	template <typename TAccessType, typename... TCtx>
	static void AddElementInstance(const std::tuple<TCtx*...>& Contexts, FInstanceSet& Out)
	{
		if constexpr (TAccessType::Granularity == EMemoryGranularity::Element)
		{
			using FWant = typename TAccessType::FElement*;
			constexpr std::size_t Matches =
				(std::size_t{ 0 } + ... + (std::is_same_v<TCtx*, FWant> ? 1 : 0));
			static_assert(Matches <= 1,
				"MAHO_MEMORY_ACCESS: 'Element' granularity found two contexts of that element type -- which copy "
				"is ambiguous (pass exactly one)");
			if constexpr (Matches == 1)
			{
				if (!Out.Add(RegionToken<typename TAccessType::FRegion>(), std::get<FWant>(Contexts)))
				{
					ReportError("FInstanceSet: more 'Element' accesses than the set can hold");
				}
			}
		}
	}

public:

	// ── the protocol face (`CRecordable`, see `Core/Task/TaskBuffer.h`) ──────────────────────────────────
	//
	// Three names, and they are the ONLY thing the recording protocol ever reaches. The `void*` is the seam: the
	// recorder cannot name a ledger, so this layer casts it back, in one place, in `Edges`.

	/// @brief The TYPE token, as the protocol names it (`CRecordable::Type`).
	/// @return The token (never dereferenced, only compared).
	[[nodiscard]] static const void* Type() noexcept { return TypeToken(); }

	/// @brief The edges, as the recording's thunk (`CRecordable::Edges`).
	/// @param User The layer's object (`FMemoryAccessLedger`, in this layer).
	/// @param Key The key being submitted.
	/// @param Frame The frame that key belongs to.
	/// @param Instances Which copy of each region this node touches.
	/// @return The earlier keys this node must wait for.
	[[nodiscard]] static FTaskEdges Edges(void* User, FTaskKey Key, std::uint64_t Frame,
		const FInstanceSet& Instances)
	{
		return Derive(*static_cast<FMemoryAccessLedger*>(User), Key, Frame, Instances);
	}
};

/// @brief Declares what a CALLABLE touches -- the one syntax for all three kinds of "function", because all three
///        are the same thing: a static access declaration anchored to a callee.
///
///     // a FREE function: a declaration (includable), not a node (no instance to run on)
///     inline void Integrate(float& P, const float& V, float Dt) { P += V * Dt; }
///     MAHO_DECLARE_FUNCTION_BINDING(FIntegrate, &Integrate,
///         MAHO_MEMORY_ACCESS_WRITE(FLight::Position),
///         MAHO_MEMORY_ACCESS_READ(FLight::Velocity));
///
///     // a MEMBER function -- including a task shape's implementation: a node kind
///     MAHO_DECLARE_FUNCTION_BINDING(FLightSwarm,
///         static_cast<void (FLight::*)(float)>(&FLight::Swarm),
///         MAHO_MEMORY_ACCESS_WRITE(FLight::Position));
///
/// The cast pins WHICH overload (that is what a task's shape name used to do), and it is checked where it is
/// written: a typo, an ambiguous overload or a deleted function fails at the declaration.
///
/// What the macro emits: the accesses type (the metadata: `List` + `TagName` + the filed rows) and the anchor
/// (`using Name = TFunctionBinding<...>`). `Name` is what `Record<Name>()` and `TTaskBatch<Name>{...}` take, and
/// what `MAHO_ACCESS_INCLUDE(Name)` includes.
/// @param Name The node kind's name (its metadata rows are keyed by it, so it must be unique).
/// @param Function The callable (`&FreeFunction`, or a cast member pointer to pin the overload).
/// @param ... Its access fragments (`MAHO_MEMORY_ACCESS_READ/WRITE`/`INCLUDE`/`NONE`).
#define MAHO_DECLARE_FUNCTION_BINDING(Name, Function, ...)                                              \
	struct Name##Accesses                                                                                \
	{                                                                                                    \
		MAHO_ACCESS_MEMBERS(Name, __VA_ARGS__);                                                          \
	};                                                                                                   \
	using Name = ::Maho::Core::TFunctionBinding<(Function), Name##Accesses>

/// @brief A SUPPLY: the instances and contexts ONE node kind runs on -- what a template recording is submitted
///        with. Capacity 1 is the ordinary single-node entry; a span is a run (the count only the data knows).
///
///     // recording: structure only (which kinds, in which order)
///     Buffer.Begin();
///     Buffer.Record<FLightSwarm>();
///     Buffer.Record<FWorldSwarm>();
///     Buffer.Record<FLightSwarm>();
///     Buffer.End();
///
///     // submit: what each kind runs on
///     System.Submit(Buffer,
///         TTaskBatch<FLightSwarm>{ Lights[0], Dt },
///         TTaskBatch<FWorldSwarm>{ World, Dt },
///         TTaskBatch<FLightSwarm>{ Lights[1], Dt });
///
///     // ... or, when the count comes from the data (200 lights):
///     for (int Index = 0; Index < Count; ++Index) { Buffer.Record<FLightSwarm>(); }
///     System.Submit(Buffer, TTaskBatch<FLightSwarm>{ std::span{ Lights, Count }, Dt });
///
/// ## One type, one rule
///
/// A supply serves nodes of ITS type, in recorded order, until its capacity runs out -- which is why a
/// one-node entry and an N-node run are the SAME type with a different capacity, and why the supply list's own
/// order never matters. The pairing is still visible at the call site ("one entry per recorded node"), it just
/// cannot be got wrong by reordering.
///
/// The contexts are kept BY ADDRESS (a context is never copied, and never captured by a recording): they must
/// outlive the `Submit` call, and so must the instances.
/// @tparam TBinding The node kind (a `CBinding`: an access declaration anchored to a MEMBER function, so it has
///         an owner and a signature -- a free function's declaration has no owner and cannot be supplied).
template <typename TBinding>
	requires CBinding<TBinding>
class TTaskBatch
{
public:
	/// @brief The owner type (what the instances are).
	using FOwner = typename TBinding::FOwner;

	/// @brief The context pointers the shape takes.
	using FContexts = typename TContextPointers<typename TBinding::FSignature>::FType;

	/// @brief A run of instances, all sharing the contexts (one node each).
	/// @tparam TArgs The contexts (must be exactly the shape's parameters).
	/// @param InOwners The instances, in recorded order (must outlive the `Submit` call).
	/// @param Args The contexts (kept by ADDRESS: they must outlive the `Submit` call).
	template <typename... TArgs>
		requires std::is_same_v<std::tuple<TArgs*...>, FContexts>
	explicit TTaskBatch(std::span<FOwner> InOwners, TArgs&... Args)
		: Owners(InOwners)
		, Contexts(&Args...)
	{
	}

	/// @brief ONE node: the same thing with capacity 1 (the form that reads as "this node, on this object").
	/// @tparam TArgs The contexts (must be exactly the shape's parameters).
	/// @param Owner The instance.
	/// @param Args The contexts (kept by ADDRESS: they must outlive the `Submit` call).
	template <typename... TArgs>
		requires std::is_same_v<std::tuple<TArgs*...>, FContexts>
	explicit TTaskBatch(FOwner& Owner, TArgs&... Args)
		: Owners(&Owner, 1)
		, Contexts(&Args...)
	{
	}

	/// @brief The type this supply is for (what the recorded node must be).
	/// @return The token.
	[[nodiscard]] static const void* Type() noexcept { return TBinding::TypeToken(); }

	/// @brief How many nodes of that type it can serve (one per instance).
	/// @return The instance count.
	[[nodiscard]] std::size_t Capacity() const noexcept { return Owners.size(); }

	/// @brief Builds the n-th node it serves.
	/// @param Occurrence Which node of this type, in recorded order.
	/// @param OutInstances Filled with which copy of each region the node touches (the object, plus the element
	///        each `Element` access named).
	/// @return The node; an empty `Body` when the run has no more instances.
	[[nodiscard]] FTaskDesc Apply(std::size_t Occurrence, FInstanceSet& OutInstances) const
	{
		if (Occurrence >= Owners.size())
		{
			return FTaskDesc{};
		}
		FOwner& Owner = Owners[Occurrence];
		TBinding::FillInstances(&Owner, Contexts, OutInstances);
		FTaskDesc Out;
		std::apply([&](auto*... Context)
			{
				Out = TBinding::Node(INDEX_NONE, Owner, *Context...);
			}, Contexts);
		return Out;
	}

private:
	/// @brief The instances, in recorded order.
	std::span<FOwner> Owners;

	/// @brief The contexts they share.
	FContexts Contexts;
};

/// @brief The dispatcher this layer's declarations are worth on: the protocol's template bound to the ledger.
using FTaskDispatcher = TTaskDispatcher<FMemoryAccessLedger>;

/// @brief The one-stop environment of this layer: graph + frame clock + ledger.
using FTaskSystem = TTaskSystem<FMemoryAccessLedger>;

}
}
