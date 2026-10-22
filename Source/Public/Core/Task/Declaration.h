/// @file
/// @brief The DECLARATION PROTOCOL: the SHAPES a declared thing must have, stated once as concepts -- no macro,
///        no class body, no storage, no graph, no ledger.
///
/// This header answers only "what does it MEAN to have declared one of these", so that every consumer (a
/// recording, a supply, a submit, a ledger, a dump) can be constrained by the SHAPE and never by the spelling.
/// How a layer WRITES a declaration is a layer above this one:
///
///   | written as | lives in |
///   |---|---|
///   | a task interface (`MAHO_BEGIN_DECLARE_TASK`, one pure virtual per shape) | `Core/Task/TaskDeclaration.h` |
///   | a field / a region / an access fragment (`MAHO_FIELD`, `MAHO_DECLARE_REGION`, `MAHO_MEMORY_ACCESS_*`) | `Core/Task/Region.h` |
///   | a node kind (`MAHO_DECLARE_FUNCTION_BINDING`, any callable) | `Core/Task/Binding.h` |
///   | a supply (`TTaskBatch`) | `Core/Task/Binding.h` |
///   | what a declared task is MADE OF (`TTaskSignature`, `RunTask`) | `Core/Task/Task.h` |
///
/// The rule that keeps this file honest: **delete every macro and every class body in the folder; what still
/// compiles is this.** A concept may name a type's members, but it may not know how they got there -- which is
/// what lets a second implementation of any of them (a hand-written node kind, a test double, a layer with no
/// access declaration at all) be a first-class citizen.
#pragma once


#include <Core/Task/TaskBuilder.h>

#include <concepts>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <type_traits>

namespace Maho
{
namespace Core
{

/// @brief Whether a type is a TASK: it names itself, and it names the one method its shapes are called through.
///
/// Both clauses are what make it USABLE: a name alone would be a key, not a unit of work.
template <typename TTaskType>
concept CTask = requires
{
	{ TTaskType::StaticName() } -> std::convertible_to<std::string_view>;
	{ TTaskType::MethodName() } -> std::convertible_to<std::string_view>;
};

/// @brief Whether `TShape` is one of `TTaskType`'s declared shapes.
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

/// @brief Whether a type is the ACCESS DECLARATION a node kind carries: a type list of `(region, mode)` pairs,
///        plus the readable name a dump and the honesty check print.
///
/// What `MAHO_DECLARE_FUNCTION_BINDING` emits as `<Name>Accesses`. There is no "undeclared" variant: a node kind
/// always carries one (an empty list is `MAHO_ACCESS_NONE`, which is how a node that touches no memory says
/// so). It is a SHAPE, so the ledger, the binding and the verdict can all name it without agreeing on how it
/// is written.
template <typename T>
concept CAccessDeclaration = requires
{
	typename T::List;
	{ T::TagName } -> std::convertible_to<std::string_view>;
};

/// @brief The WEAKER question the derivation asks: "does this thing carry an access list at all?"
///
/// The ledger only ever iterates `List`, so a binding whose declaration carries nothing else is still derivable
/// from -- and a declaration that was never registered (no `TagName` row) is still a valid list of accesses.
template <typename TDecl>
concept CHasDeclaredAccesses = requires { typename TDecl::List; };

/// @brief What a RECORDABLE type promises a recording -- the ONE hole the declaration layer fills.
///
/// A recording stores three things per node, and all three come from the type it names:
///
///   * `StaticKey(Position)` -- the STATIC half of the key (the instance and the frame are the submit's half,
///     see `CombineKey`);
///   * `Type()` -- an opaque token that pairs a recorded node with the supply meant for it;
///   * `Edges(User, Key, Frame, Instance)` -- the predecessors, derived from whatever the type declared.
///
/// The `User` is the layer's own object, carried as `void*` and never inspected by the protocol: its job is to
/// hand it back to the same type that asked for it.
/// @tparam T The candidate (a binding, in the declaration layer).
template <typename T>
concept CRecordable = requires (void* User, FTaskKey Key, std::uint64_t Frame, const FInstanceSet& Instances,
	std::uint64_t Sub)
{
	{ T::StaticKey(Sub) } -> std::same_as<FTaskKey>;
	{ T::Type() } -> std::same_as<const void*>;
	{ T::Edges(User, Key, Frame, Instances) } -> std::same_as<FTaskEdges>;
};

/// @brief What a SUPPLY ENTRY promises: a type, a capacity, and a way to build one node of it.
///
/// There is ONE matching rule and it needs nothing more than this: a supply serves nodes of ITS type, in
/// recorded order, until its capacity runs out. A "single node" entry is capacity 1 -- not a second kind.
/// @tparam T The candidate entry type.
template <typename T>
concept CSupplyEntry = requires (const T& Entry, std::size_t Occurrence, FInstanceSet& Instances)
{
	{ T::Type() } -> std::same_as<const void*>;
	{ Entry.Capacity() } -> std::convertible_to<std::size_t>;
	{ Entry.Apply(Occurrence, Instances) } -> std::same_as<FTaskDesc>;
};

/// @brief Whether a type can BUILD one node: `Node(Key, Owner, Contexts...)` exists for exactly the contexts the
///        binding's signature takes.
///
/// It is what lets `CBinding` stay a single sentence instead of a pile of member checks: the signature is
/// decomposed here, so the check is the real call the supply will make. The `bOwner` axis is what keeps an
/// OWNERLESS binding (a free function, which is a declaration and nothing more) out of the owner-check
/// without forming `void&` anywhere.
/// @tparam TBinding The candidate binding.
/// @tparam TSignature Its signature.
/// @tparam bOwner Whether the binding has an owner at all (`TBinding::bNode`).
template <typename TBinding, typename TSignature, bool bOwner = TBinding::bNode>
struct TBuildsNode : std::false_type
{
};

/// @brief The one case there is: a signature of N parameters, on a binding that HAS an owner.
/// @tparam TBinding The candidate binding.
/// @tparam TArgs The signature's parameters.
template <typename TBinding, typename... TArgs>
struct TBuildsNode<TBinding, void(TArgs...), true> : std::bool_constant<requires (typename TBinding::FOwner& Owner,
	TArgs&... Args)
{
	{ TBinding::Node(FTaskKey{}, Owner, Args...) } -> std::same_as<FTaskDesc>;
}>
{
};

/// @brief The BINDING PROTOCOL -- what a declared node kind is, stated once, for whoever wants to name one.
///
/// It is deliberately assembled from the pieces a binding must already have:
///
///   * `CRecordable` -- the recording protocol (the static key half, the type token, the derivation);
///   * `FSignature` -- what a supply needs to hand over contexts and to rebuild the call;
///   * `bNode` -- whether the anchor has an OWNER at all (`false` for a free function, which is a declaration
///     and nothing more: there is no instance to run it on);
///   * `Node` -- the closure, called with exactly the contexts of `FSignature`.
///
/// One implementation is what `MAHO_DECLARE_FUNCTION_BINDING` emits. A hand-written one is a first-class citizen
/// as long as it satisfies this. Everything that consumes a node kind is constrained by THIS, not by the class.
///
/// A node kind ALWAYS carries an access declaration: that is `CAccessDeclaration`, a separate requirement, made
/// where the declaration is written -- a node that touches no memory says so with `MAHO_ACCESS_NONE`.
/// @tparam T The candidate.
template <typename T>
concept CBinding = CRecordable<T> && requires
{
	typename T::FSignature;
	requires T::bNode;
	requires TBuildsNode<T, typename T::FSignature>::value;
};

}
}
