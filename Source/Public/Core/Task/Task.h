/// @file
/// @brief The TASK MODEL: what a declared task is made of, and the two helpers that read it -- a signature's
///        contexts (`TTaskSignature`) and a run through the task (`RunTask`).
///
/// The SYNTAX that spells a task lives one header up (`Core/Task/TaskDeclaration.h`), and the protocol it must
/// satisfy is `CBinding`'s other half (`Core/Task/Declaration.h`: `CTask` / `CTaskShape` / `CTaskRunnable`).
/// This file is the middle: the pieces those two need in order to agree.
///
/// ## What a declared task provides (the protocol, in prose)
///
/// A task is a NAMED set of overloads of ONE method, and it is an INTERFACE: an owner inherits it and overrides
/// every declared shape, so "may use this task" is a compiler check at the owner. A declaration therefore has
/// to carry four things, one per clause of the protocol:
///
///   | the task provides | says | checked by |
///   |---|---|---|
///   | `StaticName()` | its identity (a literal: stable across a module, readable in a dump) | `CTask` |
///   | `MethodName()` | the one method its shapes are overloads of | `CTask` |
///   | `FMethod<Signature>` | one SHAPE: `bShape`, `FSignature`, `FContexts` | `CTaskShape` |
///   | `Run(Owner, Contexts…)` | the one way a call reaches a shape | `CTaskRunnable` |
///
/// A shape's identity IS its signature (`ITick::FMethod<void(int&, float)>`): nothing about a shape is named by
/// hand, and that one type is simultaneously the shape's identity (what a builder names), its contract
/// (`FSignature` / `FContexts`) and the handle a derivation is fed with.
///
/// ## What a task is NOT
///
///   * **not a key**: a task type names the work; a key names one RUN of it (see the key contract in
///     `Core/Task/TaskBuilder.h`).
///   * **not a lifetime**: creating and destroying belongs to whoever owns the objects (see
///     `Core/Task/AccessDerivation.h` -- a ledger orders, it never judges).
///   * **not an ordering policy**: what a shape touches is declared by its BINDING
///     (`MAHO_DECLARE_FUNCTION_BINDING` in `Core/Task/TaskBinding.h`) -- two owners implementing one signature may
///     touch completely different memory.
///   * **not stateful in itself**: a task carries no instance state. The CONTEXTS are what a run is given and
///     the OWNER is what implements them.
#pragma once


#include <Core/Task/Declaration.h>
#include <Core/TypeList.h>

#include <string_view>
#include <type_traits>

namespace Maho
{
namespace Core
{

/// @brief What one overload's SIGNATURE says about its run: the contexts it is handed, and that it returns
///        nothing.
///
/// An entry spells its contract as a function type (`void(FMyContext&)`) rather than as a list of context
/// types, because that is where the compiler can check it: the return type has to be `void` (a node's result
/// is never read), and there has to be at least one parameter (a task with no context would have nothing to
/// hand over). The runner hands every context as an LVALUE, so a parameter may be by value or by reference
/// -- the callee's parameter list is its own business. Spelling the reference (`void(FContext&)`) is the more
/// accurate description of the hand-over, and it is what `FContexts` then reports.
///
/// Two parameters and more are fine -- but the preprocessor reads a comma inside a macro argument as an
/// argument separator, so a multi-parameter signature must be written in PARENTHESES at the declaration
/// (`(int&, float)`, a parameter list) and is a plain type everywhere else (`TTaskSignature<void(int&, float)>`).
/// @tparam TSignature The declared signature.
template <typename TSignature>
struct TTaskSignature;

/// @brief The one case there is: a signature of N parameters, returning `void`.
/// @tparam TReturn The declared return type (must be `void`: a node's result is never read).
/// @tparam TParams The contexts, in the order the callee receives them.
template <typename TReturn, typename... TParams>
struct TTaskSignature<TReturn(TParams...)>
{
	/// @brief Whether the declaration is usable as an overload's contract.
	static_assert(std::is_void_v<TReturn>,
		"a task's signature must return void: a node's result is never read");

	/// @brief Whether there is anything to hand over at all.
	static_assert(sizeof...(TParams) > 0,
		"a task is given at least one context object: declare void(FContext&)");

	/// @brief The contexts a run of this overload is given, in the callee's order.
	using FContexts = TTypeList<TParams...>;

	/// @brief The same list, NORMALIZED: top-level references dropped. This is the form a call site's
	///        arguments deduce to (a function parameter of type `T&...` deduces `T`), so it is what the
	///        per-overload `Run` overload is constrained against -- a call whose shapes no entry declared does
	///        not resolve at all.
	using FNormalized = TTypeList<std::remove_reference_t<TParams>...>;
};


/// @brief Runs a task for an owner -- the spelling a builder uses when it holds the task as a template
///        parameter (it forwards to the declaration's `Run`, so the method name never appears twice).
/// @tparam TTaskType The task declaration.
/// @tparam TOwner The owner implementing the overload.
/// @tparam TArgs The contexts of this run.
/// @param Owner The owner.
/// @param Args The contexts.
template <typename TTaskType, typename TOwner, typename... TArgs>
	requires CTask<TTaskType>
void RunTask(TOwner& Owner, TArgs&... Args)
{
	TTaskType::Run(Owner, Args...);
}

}
}
