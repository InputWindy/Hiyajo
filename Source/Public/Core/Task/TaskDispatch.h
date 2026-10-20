/// @file
/// @brief The DECLARATION layer: one task (an INTERFACE) paired with one OWNER TYPE, the access declaration that
///        pair carries, and the supplies it records with.
///
/// This is the layer ABOVE the recording protocol (`Core/Task/TaskBuffer.h`). The protocol knows a recording, a
/// supply and a frame; it does not know that memory exists. What is added here is the claim/verdict pair:
///
///   * **the claim** -- a `TTypeList` of `(region, mode)` pairs next to the implementation
///     (`MAHO_DECLARE_TASK_BINDING`), which is what the derivation is computed from;
///   * **the verdict** -- a Debug-only observation of what the body actually touched, compared with the claim
///     (`FAccessObservation`, installed in the closure `Node` builds).
///
/// A binding is a NAME, not an object: it holds no state, performs nothing, and is never constructed. What it
/// is, is the pair "(this task) on (this owner type) and (this shape)", and the statics below are how a recorder
/// reaches what that pair implies. It is the closest thing here to a Vulkan pipeline + descriptor layout: which
/// code runs, which contexts it is handed, and how such a node is named.
///
/// The three steps, when a layer drives a node by hand:
///
///     using FBinding = TTaskBinding<FWorld, ITick>;                // this task, on this owner TYPE
///     using FShape    = ITick::FMethod<void(int&)>;                  // one of its shapes
///
///     const FTaskKey Key = FBinding::KeyOf<FShape>(Frame);              // (1) the key
///     const FDerivationResult Edges
///         = FBinding::Derive<FShape>(Ledger, Key);                      // (2) the edges, from the shape
///     Graph.Submit(FBinding::Node<FShape>(Key, World, Delta),
///         Edges.Predecessors);                                           // (3) the closure, submitted
///
/// (A recorder does the same three steps, but splits them: the stable half of the key at record time, the frame,
/// the edges and the supplies at submit -- see `FTaskBuffer`.)
///
/// ## What the binding does NOT decide
///
///   * **what a node IS**. `KeyOf` is a REFERENCE policy (read it below): whether two owners of this type, or
///     two shapes, are one node or two is the CALLER's answer, and a caller with other rules computes its own
///     key -- the graph only ever sees the number. The one thing a policy must not do is hand the same key to
///     two nodes that are in flight together, because that collision is fatal by construction.
///   * **who owns the contexts**. `Node` captures the owner and the contexts BY REFERENCE: they must outlive
///     the graph's fence, exactly like any other closure handed to `FTaskGraph` (a context that is copied
///     would be the wrong default here -- a frame's context holds its own locks and buffers).
///   * **when a generation turns**. The ledger ages itself by the frame every `Record` carries, and the
///     dispatcher is what opens a frame: nothing here owns a clock.
///   * **where a node is submitted**. There is no `Submit` here on purpose: the caller already holds its
///     dispatcher, and one line of its own reads better than a policy this layer would have to invent.
#pragma once


#include <Core/Task/AccessDerivation.h>
#include <Core/Task/Task.h>
#include <Core/Task/TaskBuffer.h>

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

/// @brief Whether `TShape` is one of `TTaskType`'s DECLARED shapes.
///
/// A shape's identity is a specialization of the task's own member template (`TTaskType::FMethod<Signature>`),
/// so this is an exact answer rather than a name comparison: a shape of ANOTHER task is a different type and
/// does not satisfy it, and so does the primary -- which is why a signature nobody declared is rejected at
/// compile time (`FMethod<void(char)>` is the primary, and the primary is not a shape).
/// @tparam TTaskType The task.
/// @tparam TShape The shape to test.
template <typename TTaskType, typename TShape>
concept CTaskShape = requires
{
	{ TShape::bShape } -> std::convertible_to<bool>;
	typename TShape::FSignature;
	requires std::is_same_v<TShape, typename TTaskType::template FMethod<typename TShape::FSignature>>;
};

/// @brief Whether a task can be run with exactly these contexts on this owner -- i.e. whether some shape
///        declared that call. The compile-time face of the interface: what `Run` accepts is what was declared.
///
/// The owner is only NAMED here, never used: an unsatisfied shape fails on the constraints alone (the body is
/// never instantiated), so the test is about the task's declared shapes, not about what the owner happens to
/// implement.
/// @tparam TTaskType The task.
/// @tparam TOwner The owner type.
/// @tparam TArgs The contexts of the call.
template <typename TTaskType, typename TOwner, typename... TArgs>
concept CTaskRunnable = requires(TOwner& Owner, TArgs&... Args)
{
	TTaskType::Run(Owner, Args...);
};

/// @brief A layer's OWN identity for one owner INSTANCE -- and the only thing that tells two instances of one
///        owner type apart in a key.
///
/// It is the caller's number, deliberately: an instance's ADDRESS would be stable within a run but means
/// nothing (it drifts with the layout, and a moved owner changes it), while a number the layer chose can be
/// derived from something it already has -- a frame's name (resolve it to a store row's address and use that:
/// process-unique and equal in every module, see `DeclarationToken`), a collector's slot index, or a counter.
///
/// The default is ZERO, i.e. "this owner type runs once here" -- the ordinary case, and the one that needs no
/// identity at all. A layer that runs two instances of one type in one graph must pass distinct ones for
/// them, or the two nodes get one key and the graph reports the collision (which is fatal by construction,
/// see the key contract) rather than quietly sharing a slot.
struct FInstanceId
{
	/// @brief The caller's number. Zero means "the only instance of this owner type".
	std::uint64_t Value = 0;
};

/// @brief The metadata axis a registered binding's row is filed under (diagnostics: what a dump lists).
inline constexpr std::string_view KTaskBindingRow = "TaskBinding";

/// @brief Files one binding row `(KTaskBindingRow, "Owner|Task|Signature", "")`. Called by the macro below;
///        the row is what a dump or an audit reads, never what a lookup goes through (the compiler is the table).
/// @param Row The row's key.
/// @return True (so it can initialize a namespace-scope `const bool`).
[[nodiscard]] inline bool RegisterTaskBindingRow(std::string_view Row)
{
	GetMetaData().Register(KTaskBindingRow, Row, "");
	return true;
}

/// @brief The BINDING a `(Owner, Method, Signature)` names -- i.e. "the `<Signature>` version of `<Method>`, on
///        `<Owner>`" -- as a TYPE. This is what a call site "looks up": the compiler resolves it, so a wrong
///        owner, a task that was never declared, or a signature that task never declared is a compile error.
///
/// The signature is written as the method's PARAMETER LIST, in parentheses, like every other signature in
/// this folder (a comma inside a macro argument would split it): `MAHO_TASK_BINDING(FOwner, Tick, (int&))`.
/// The function type is completed here (`void(int&)`), which is what the shape is keyed by.
/// @param Owner The owner type.
/// @param Method The method, whose task name is derived exactly as `MAHO_BEGIN_DECLARE_TASK` derives it
///        (`Tick` -> `ITick`).
/// @param Signature The shape's parameter list, in parentheses.
#define MAHO_TASK_BINDING(Owner, Method, Signature)                                                      \
	::Maho::Core::TTaskBinding<Owner, MAHO_TASK_NAME(Method),                                            \
		typename MAHO_TASK_NAME(Method)::template FMethod<void (MAHO_TASK_UNPAREN(Signature))>>

/// @brief Declares ONE node kind: "the `<Signature>` version of `<Method>`, on `<Owner>`, touches THIS" --
///        checked where it is written, filed as one metadata row, and giving the linker nothing to look up.
///
/// This is where access control is declared, because this is where the implementing function is known: a shape
/// alone (`void(int&)`) may be implemented by many owners that touch completely different memory.
///
/// It is also where the node kind gets its NAME, so nothing else has to be written: `Name` is the type a
/// recorder names (`Buffer.Record<FWorldTick>()`), and it is spelled here once rather than derived -- one owner
/// may bind several shapes of one method, and only the author knows which is which.
///
///     MAHO_DECLARE_TASK_BINDING(FWorldTick, FWorld, Tick, (FEntity&, int&),
///         MAHO_MEMORY_ACCESS_WRITE(FEntity::Position),       // the memory; the macro appends `Region`
///         MAHO_MEMORY_ACCESS_READ(FEntity::Scale));
///     // -> using FWorldTick = TTaskBinding<FWorld, ITick, ITick::FMethod<void(FEntity&, int&)>, FWorldTickAccesses>;
///     //    + the nested FWorldTickAccesses type that carries the two accesses
///
/// Write it anywhere a namespace-scope declaration may go -- next to the implementation it describes, in the
/// OWNER's namespace, is the natural place: the access declaration is a nested TYPE carried as a template
/// argument, so nothing has to be specialized in `Maho::Core` (which would confine it to `Maho`/global).
///
/// The fragments cannot be split across several calls: the declaration IS one type list, and a list cannot be
/// grown by separate macro invocations.
/// @param Name The node type's name (what a recorder names; see `MAHO_TASK_BINDING` for the type-level form).
/// @param Owner The owner type: a namespace-scope type that must INHERIT the task (a task is an interface, and a
///        binding is an implementation of it).
/// @param Method The method (its task is derived: `Tick` -> `ITick`).
/// @param Signature The shape's parameter list, in parentheses.
/// @param ... Its access fragments (`MAHO_MEMORY_ACCESS_READ/WRITE`/`INCLUDE`/`NONE`).
#define MAHO_DECLARE_TASK_BINDING(Name, Owner, Method, Signature, ...)                                   \
	/** @brief What this implementation touches on this shape -- a TYPE, so the binding can carry it. */   \
	struct Name##Accesses                                                                                \
	{                                                                                                    \
		/** @brief The memory (composed by the compiler). */                                             \
		using List = ::Maho::TCatch<__VA_ARGS__>::Type;                                                  \
                                                                                                         \
		/** @brief Whether a declaration was written (the ledger refuses a binding without one). */       \
		static constexpr bool bDeclared = true;                                                          \
                                                                                                         \
		/** @brief The readable name (`owner|method|signature`): rows and dumps are keyed by it. */       \
		inline static const std::string_view TagName = #Owner "|" #Method "|" #Signature;                \
                                                                                                         \
		/** @brief Files the diagnostic rows, once, at load time. */                                     \
		inline static const bool bFiled = ::Maho::Core::RegisterDeclaredAccesses(TagName, List{});        \
	};                                                                                                   \
                                                                                                         \
	static_assert(std::is_base_of_v<MAHO_TASK_NAME(Method), Owner>,                                      \
		"MAHO_DECLARE_TASK_BINDING: the owner must IMPLEMENT the task's interface (inherit from it)");   \
                                                                                                         \
	/** @brief The node TYPE this declaration names (what a recorder records). */                        \
	using Name = ::Maho::Core::TTaskBinding<Owner, MAHO_TASK_NAME(Method),                               \
		typename MAHO_TASK_NAME(Method)::template FMethod<void (MAHO_TASK_UNPAREN(Signature))>,           \
		Name##Accesses>

/// @brief The access declaration a binding type carries, when nobody declared one.
///
/// Deliberately inert: an empty list, and `bDeclared` false. A binding that never DERIVES (it only names a key
/// or builds a node) is still usable; anything that needs the memory accesses says so at the place that needs
/// it (`TTaskBinding::Edges`), which is where the diagnostic belongs.
struct FNoBindingAccesses
{
	/// @brief No accesses.
	using List = ::Maho::TTypeList<>;

	/// @brief Whether a declaration was written (no).
	static constexpr bool bDeclared = false;

	/// @brief What a dump prints for it.
	inline static const std::string_view TagName = "<undeclared binding>";
};

/// @brief The binding: ONE node kind -- a task, ONE of its shapes, and the OWNER TYPE that runs it.
///
/// Folding the shape in is what makes a binding a *node kind* rather than a filter: `Buffer.Record<FIntTick>()`
/// names everything the recorder needs, and a shape that task never declared fails at the ALIAS, not at a call
/// site. The OWNER is a template parameter and not a value, because it is what makes the node KIND static:
/// `Run` names `TOwner`'s implementation at compile time, per owner type, with no lookup -- the vtable the
/// task's interface declares is never consulted to find WHICH node runs, only (at most) to reach the body of
/// the shape the owner already committed to by inheriting.
///
/// It is a NAME, not an object: no state, nothing performed, never constructed. Write it as an alias (or with
/// `MAHO_TASK_BINDING`), and let `MAHO_DECLARE_TASK_BINDING` supply its access declaration.
///
/// ## Its two faces
///
///   * **the claim** -- `List` / `TagName` / `bDeclared` (what the ledger derives from, what a dump prints), and
///     `Node`, which also installs the Debug verdict;
///   * **the protocol** -- `Type` / `StableKey` / `Edges`, the three statics `CRecordable` requires. They are
///     what makes `FTaskBuffer::Record<TBinding>()` a pure forwarding: the recorder never learns what a
///     declaration is, and the declaration never learns what a recording is.
/// @tparam TOwner The owner type whose method the shape is called on.
/// @tparam TTaskType The task declaration.
/// @tparam TShape One of that task's declared shapes.
/// @tparam TAccesses The ACCESS DECLARATION this binding carries (what `MAHO_DECLARE_TASK_BINDING` defines next
///         to the implementation: `List`, `bDeclared`, `TagName`, `bFiled`). It is a template PARAMETER rather
///         than a specialization looked up from here, because that is what lets the declaration live in the
///         owner's own namespace -- an explicit specialization of a `Maho::Core` template may not (MSVC C2888).
template <typename TOwner, typename TTaskType, typename TShape, typename TAccesses = FNoBindingAccesses>
	requires (CTask<TTaskType> && CTaskShape<TTaskType, TShape> && std::is_base_of_v<TTaskType, TOwner>)
class TTaskBinding
{
public:
	/// @brief The task this binding runs.
	using FTask = TTaskType;

	/// @brief The owner type it runs it on.
	using FOwner = TOwner;

	/// @brief The shape it runs (a node kind's signature).
	using FShape = TShape;

	/// @brief The ACCESS DECLARATION it carries (`List` / `TagName` / `bDeclared`) -- what a dump reads.
	using FAccesses = TAccesses;

	/// @brief Its access LIST, exposed so a binding can be INCLUDED like a declaration:
	///        `MAHO_ACCESS_INCLUDE(FLightSwarm)` means "this node touches what that node touches".
	using List = typename TAccesses::List;

	/// @brief The declaration's readable name (see `FAccesses`).
	inline static const std::string_view TagName = TAccesses::TagName;

	/// @brief Whether the accesses were actually declared (see `FNoBindingAccesses`).
	static constexpr bool bDeclared = TAccesses::bDeclared;

	/// @brief Folds one more value into a key (see `MixKey`; kept here so a policy reads as one expression).
	/// @param Key The key being built (updated in place).
	/// @param Value The value to fold in.
	static void Mix(FTaskKey& Key, std::uint64_t Value) noexcept { MixKey(Key, Value); }

	/// @brief The TYPE token: the metadata row of this `(owner, task, shape)` -- what a template record names.
	///
	/// It is the first term of `StableKeyOf` too, so "which type" and "which key" cannot drift apart; and it is a
	/// process-unique row address, so a recording made in one module names the same type in another.
	/// @return The token (never dereferenced, only compared).
	[[nodiscard]] static const void* TypeToken() noexcept
	{
		return ::Maho::TypeToken<TTaskBinding<TOwner, TTaskType, TShape, TAccesses>>();
	}

	/// @brief The STABLE half of a node's key: everything that does NOT change from frame to frame.
	///
	/// This is what a RECORDING keeps. The frame is folded in at SUBMIT (see `KeyOf`), which is what makes a
	/// recording reusable across frames at all: the same recorded frame submitted in one frame and in the next
	/// names two different nodes with one recording.
	///
	/// Its first term is the BINDING's own token -- the row of `(owner, task, shape)` -- so the owner TYPE is
	/// inside it already (one task serves any number of owners, and two of them are two node types), and a
	/// binding nobody declared has no token at all: it cannot even be named.
	/// @param Id The instance identity (default: the only instance of this owner type).
	/// @param Sub A discriminator for a second node of the same shape, instance and frame.
	/// @return The stable half.
	[[nodiscard]] static FTaskKey StableKeyOf(FInstanceId Id = {}, std::uint64_t Sub = 0) noexcept
	{
		FTaskKey Key = 0xcbf29ce484222325ull;
		Mix(Key, reinterpret_cast<std::uintptr_t>(TypeToken()));
		Mix(Key, Id.Value);
		Mix(Key, Sub);
		return Key;
	}

	/// @brief The REFERENCE key policy: one key per (shape, owner TYPE, instance, frame, sub) -- the stable half
	///        above with the frame folded in.
	///
	/// Every term of it is a value the LAYER can recompute, and none of them is an object's address:
	///
	///   * the SHAPE's token, not its name (see `DeclarationToken`): it implies BOTH the task and the signature;
	///   * the owner TYPE's token (see `TypeToken`), because ONE task serves ANY number of owner types: two
	///     types running the same shape in one frame are two nodes, and without this term they would be handed
	///     the same key -- which the graph refuses as fatal. It is the RTTI-free stand-in for `typeid`;
	///   * the INSTANCE identity, which the caller supplies (see `FInstanceId`);
	///   * the FRAME, because the key contract calls for an absolute frame (never a slot).
	///
	/// A caller replacing this policy should keep the property all of them have: the value must be recomputable
	/// by whoever names the node later (a cross-frame edge is declared by naming a key).
	/// @param Frame The caller's absolute frame number.
	/// @param Id The instance identity (default: the only instance of this owner type).
	/// @param Sub A discriminator for a second node of the same shape, instance and frame.
	/// @return The key.
	[[nodiscard]] static FTaskKey KeyOf(std::uint64_t Frame, FInstanceId Id = {},
		std::uint64_t Sub = 0) noexcept
	{
		return FrameKey(StableKeyOf(Id, Sub), Frame);
	}

	/// @brief Derives this node kind's predecessors from ITS OWN declaration (the binding's, not the shape's:
	///        two owners implementing one signature may touch different memory).
	///
	/// The FRAME is what the ledger ages its state by (it has no clock of its own): anything K frames older is
	/// provably complete and is dropped as the region is walked.
	/// @param Ledger The ledger the caller owns and drives.
	/// @param Key The key being submitted (see `KeyOf`).
	/// @param Frame The frame that key belongs to.
	/// @param Instance The instance token (`{Region, Instance}` is what the ledger orders on).
	/// @return The earlier keys this node must wait for.
	[[nodiscard]] static FDerivationResult Derive(FMemoryAccessLedger& Ledger, FTaskKey Key,
		std::uint64_t Frame, const void* Instance)
	{
		static_assert(TAccesses::bDeclared,
			"MAHO_DECLARE_TASK_BINDING: this binding has no access declaration -- write it next to the "
			"implementation it describes (it is what the ledger derives the edges from)");
		return Ledger.Record<TAccesses>(Key, Frame, Instance);
	}

	/// @brief Builds the node: the closure the graph runs, under this key, on this owner, through this shape.
	///
	/// The closure captures the owner and the contexts BY REFERENCE (see the file comment), and it runs the
	/// declared shape -- so `Node` can only be instantiated for contexts that shape accepts.
	/// @tparam TArgs The contexts of this run (deduced; must match the shape exactly).
	/// @param Key The key this node is submitted under (see `KeyOf`).
	/// @param Owner The owner instance to run it on.
	/// @param Args The contexts of this run.
	/// @return The description the graph consumes.
	template <typename... TArgs>
		requires CTaskRunnable<TTaskType, TOwner, TArgs...>
	[[nodiscard]] static FTaskDesc Node(FTaskKey Key, TOwner& Owner, TArgs&... Args)
	{
		FTaskDesc Out;
		Out.Key = Key;
#if MAHO_DO_CHECK
		// The BINDING's row name (`owner|method|signature`): what a dump or a stall report calls this node.
		Out.DebugKey = TAccesses::TagName;
#endif
		// By reference, both: the contexts belong to the caller (see the file comment). A pack capture, so a
		// shape of any arity forwards to the same static call the task declares.
#if MAHO_DO_CHECK
		// The DECLARATION is honest? The body's handle accesses are observed here and compared with what the
		// binding declared -- both directions, once each. Diagnostics only: the derivation happened at submit.
		Out.Body = [&Owner, &Args...]()
		{
			::Maho::Core::FAccessObservation Scope;
			DeclareAll(Scope, typename TAccesses::List{});
			TTaskType::Run(Owner, Args...);
			Scope.Report(TAccesses::TagName);
		};
#else
		Out.Body = [&Owner, &Args...]() { TTaskType::Run(Owner, Args...); };
#endif
		return Out;
	}

	// ── the protocol face (`CRecordable`, see `Core/Task/TaskBuffer.h`) ──────────────────────────────────
	//
	// Three statics, and they are the ONLY thing the recording protocol ever reaches: the buffer stores them as
	// thunks and hands the user object back here. The `void*` is not a gap in the typing -- it is the seam: the
	// recorder cannot name a ledger, so the layer that CAN casts it back, in one place, here.

	/// @brief The TYPE token, as the protocol names it (`CRecordable::Type`).
	/// @return The token (never dereferenced, only compared).
	[[nodiscard]] static const void* Type() noexcept { return TypeToken(); }

	/// @brief The stable key of one recorded OCCURRENCE, as the protocol names it (`CRecordable::StableKey`).
	///
	/// No instance identity: a recording is frame-free AND instance-free (the instance arrives with the supply
	/// at submit), so two recorded nodes of one type are told apart by their occurrence alone.
	/// @param Sub The occurrence within the recording.
	/// @return The stable half.
	[[nodiscard]] static FTaskKey StableKey(std::uint64_t Sub) noexcept { return StableKeyOf({}, Sub); }

	/// @brief The edges, as the recording's thunk (`CRecordable::Edges`).
	///
	/// `User` is the layer's own object, taken as `void*` and cast back HERE -- the one place in the whole layer
	/// where the protocol's erase meets the declaration's typing. A binding with no declaration fails the
	/// static_assert below (in any configuration), never producing an empty edge set.
	/// @param User The layer's object (`FMemoryAccessLedger`, in this layer).
	/// @param Key The key being submitted.
	/// @param Frame The frame that key belongs to.
	/// @param Instance The instance token the node runs on.
	/// @return The earlier keys this node must wait for.
	[[nodiscard]] static FTaskEdges Edges(void* User, FTaskKey Key, std::uint64_t Frame,
		const void* Instance)
	{
		FDerivationResult Derived = Derive(*static_cast<FMemoryAccessLedger*>(User), Key, Frame, Instance);
		return FTaskEdges{ std::move(Derived.Predecessors) };
	}

private:
#if MAHO_DO_CHECK
	/// @brief Feeds a declaration's type list into an observation scope (Debug only: it is how the honesty
	///        check knows what the binding PROMISED).
	///
	/// Every region a declaration names is a PROPERTY's tag (a plain member has no region at all), so every one
	/// of them can be observed by the handle its body goes through -- nothing here has to be filtered out.
	/// @tparam TAccesses The declared access types.
	/// @param Scope The node's scope.
	template <typename... TAccesses>
	static void DeclareAll(::Maho::Core::FAccessObservation& Scope, TTypeList<TAccesses...>)
	{
		(Scope.Declare(::Maho::Core::RegionToken<typename TAccesses::FRegion>(),
			::Maho::Core::RegionName<typename TAccesses::FRegion>(), TAccesses::Mode), ...);
	}
#endif
};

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

/// @brief ONE node's instance and contexts, supplied at SUBMIT -- in the recording's ORDER.
///
///     // recording (structure only: which types, in which order)
///     Buffer.Begin();
///     Buffer.Record<FLightSwarm>();
///     Buffer.Record<FWorldSwarm>();
///     Buffer.Record<FLightSwarm>();
///     Buffer.End();
///
///     // every frame: one entry per recorded node, IN THE SAME ORDER
///     System.Submit(Buffer,
///         TTaskArgs<FLightSwarm>{ Lights[0], Dt },
///         TTaskArgs<FWorldSwarm>{ World, Dt },
///         TTaskArgs<FLightSwarm>{ Lights[1], Dt });
///
/// This is the other half of a template record: the recording names the TYPES, this names what each of them
/// runs on. The calls line up one-for-one, so the pairing is visible at the call site (and each node carries
/// its OWN contexts -- a per-light delta time is no different from a shared one).
/// @tparam TBinding The node type (task + owner type + shape).
template <typename TBinding>
class TTaskArgs
{
public:
	/// @brief The owner type (what an instance is).
	using FOwner = typename TBinding::FOwner;

	/// @brief The context pointers the shape takes (a type, so `std::apply` can rebuild the call).
	using FContexts = typename TContextPointers<typename TBinding::FShape::FSignature>::FType;

	/// @brief One node's instance and contexts.
	/// @tparam TArgs The contexts (must be exactly the shape's parameters).
	/// @param Owner The instance.
	/// @param Args The contexts (kept by ADDRESS: they must outlive the `Submit` call).
	template <typename... TArgs>
		requires std::is_same_v<std::tuple<TArgs*...>, FContexts>
	explicit TTaskArgs(FOwner& Owner, TArgs&... Args)
		: Instance(&Owner)
		, Contexts(&Args...)
	{
	}

	/// @brief The type this supply is for (what the matching recorded node must be).
	/// @return The token.
	[[nodiscard]] static const void* Type() noexcept { return TBinding::TypeToken(); }

	/// @brief Whether this supply covers MANY nodes of one type (a batch) rather than the next node in order.
	static constexpr bool bBatch = false;

	/// @brief How many nodes it can supply (one: it is the next node in recorded order).
	/// @return 1.
	[[nodiscard]] std::size_t Capacity() const noexcept { return 1; }

	/// @brief Builds this node (and reports which instance it runs on).
	/// @param Occurrence Unused: an aligned supply is the next node, whoever it is.
	/// @param OutInstance Filled with the instance token (what per-instance regions key on).
	/// @return The node.
	[[nodiscard]] FTaskDesc Apply(std::size_t Occurrence, const void*& OutInstance) const
	{
		(void)Occurrence;
		OutInstance = Instance;
		FTaskDesc Out;
		std::apply([&](auto*... Context)
			{
				Out = TBinding::Node(INDEX_NONE, *Instance, *Context...);
			}, Contexts);
		return Out;
	}

private:
	/// @brief The instance this node runs on.
	FOwner* Instance = nullptr;

	/// @brief This node's contexts.
	FContexts Contexts;
};

/// @brief MANY nodes of ONE type: a run of instances plus the contexts they share -- the OTHER way to supply a
/// template record, for a count only the DATA knows (200 lights).
///
///     Buffer.Begin();
///     for (int Index = 0; Index < Count; ++Index) { Buffer.Record<FLightSwarm>(); }   // structure: N nodes
///     Buffer.End();
///
///     System.Submit(Buffer, TTaskBatch<FLightSwarm>{ std::span{ Lights, Count }, Dt });
///
/// It is matched by TYPE (and consumed by occurrence), not by position, so it is the right supply when a type's
/// node count varies from frame to frame; `TTaskArgs` is the right one when the pairing should read at the call
/// site. Both may appear in one `Submit`: a batch takes every node of its type, the aligned entries take the
/// rest, in recorded order.
/// @tparam TBinding The node type (task + owner type + shape).
template <typename TBinding>
class TTaskBatch
{
public:
	/// @brief The owner type (what the instances are).
	using FOwner = typename TBinding::FOwner;

	/// @brief The context pointers the shape takes.
	using FContexts = typename TContextPointers<typename TBinding::FShape::FSignature>::FType;

	/// @brief The batch: one node per owner, all sharing the contexts.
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

	/// @brief The batch for ONE instance (shorthand for the count-of-one case).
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

	/// @brief The type this supply is for.
	/// @return The token.
	[[nodiscard]] static const void* Type() noexcept { return TBinding::TypeToken(); }

	/// @brief Whether this supply covers MANY nodes of one type (yes: that is the point of a batch).
	static constexpr bool bBatch = true;

	/// @brief How many nodes it can supply (one per owner).
	/// @return The owner count.
	[[nodiscard]] std::size_t Capacity() const noexcept { return Owners.size(); }

	/// @brief Builds the n-th node of this type.
	/// @param Occurrence Which node of this type, in recorded order.
	/// @param OutInstance Filled with the instance token (what per-instance regions key on).
	/// @return The node; an empty `Body` when the batch has run out of owners.
	[[nodiscard]] FTaskDesc Apply(std::size_t Occurrence, const void*& OutInstance) const
	{
		if (Occurrence >= Owners.size())
		{
			return FTaskDesc{};
		}
		FOwner& Owner = Owners[Occurrence];
		OutInstance = &Owner;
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
