/// @file
/// @brief The TASK DECLARATION syntax: the macros that spell a task, and the metadata row a declaration files.
///
/// This is the layer ABOVE `Core/Task/Declaration.h` (the protocol) and beside `Region.h` (which spells the
/// memory a node touches). A task is declared here and nowhere else:
///
///     MAHO_BEGIN_DECLARE_TASK(Tick)                              // declares ITick, names the method
///         MAHO_DECLARE_TASK_METHOD_OVERRIDE(Tick, (int&))        // one shape: a pure virtual + a Run
///         MAHO_DECLARE_TASK_METHOD_OVERRIDE(Tick, (Entity&, float))
///     MAHO_END_DECLARE_TASK(Tick)
///
/// ## Why it is a separate header from `Task.h`
///
/// `Task.h` holds what a declared task is MADE OF (`TTaskSignature`: a signature says which contexts a run is
/// handed, and the two helpers a call site uses). This header holds how a layer WRITES one -- and the writing is
/// a macro for two reasons that are both about the compiler: a shape must be a MEMBER of the task (an explicit
/// specialization cannot be declared inside a type), and the type must be left OPEN between the calls so each
/// shape can add to it.
///
/// ## The registration, and why it is one static member
///
/// A declaration files its own protocol row (`KTaskProtocol`) through `FTaskProtocolRegistrar` -- a namespace-scope
/// object the macro emits, not a call anyone makes. The row is what a dump or an audit reads ("this task exists,
/// its identity is `ITick`, its method is `Tick`"), and its ADDRESS is `TaskToken`: one value per process,
/// because the store is one object per process. The per-shape rows are the access declarations' (`KTaskAccess`,
/// see `Region.h`).
#pragma once


#include <Core/MetaData.h>
#include <Core/Task/Declaration.h>
#include <Core/Task/Task.h>
#include <Core/TypeList.h>

#include <string_view>
#include <type_traits>

namespace Maho
{
namespace Core
{

/// @brief The metadata axis a TASK's own protocol row is filed under (one row per task: its identity and the
///        method its overloads share). The per-overload rows are the access declarations' (`KTaskAccess`).
inline constexpr std::string_view KTaskProtocol = "Task";

/// @brief Files one task's protocol row. A registrar OBJECT at namespace scope, so a declaration becomes a row
///        without anyone calling anything (the same shape as the Engine's stage protocol row).
class FTaskProtocolRegistrar
{
public:
	/// @brief Files `(KTaskProtocol, Task, Method)`.
	/// @param Task The task's identity.
	/// @param Method The method its overloads are called through.
	FTaskProtocolRegistrar(std::string_view Task, std::string_view Method) noexcept
	{
		GetMetaData().Register(KTaskProtocol, Task, Method);
	}
};

/// @brief A task's IDENTITY TOKEN: the address of its protocol row. The same rule as
///        `DeclarationToken` (see `Core/Task/AccessDerivation.h`) -- the store is one object per process, so
///        its rows' addresses are too, which is what makes a token usable inside a key. A shape's token
///        already implies the task it belongs to; this one is for a policy that keys per task instead.
/// @tparam TTaskType The task declaration.
/// @return The token (never dereferenced, only compared and hashed).
template <typename TTaskType>
	requires CTask<TTaskType>
[[nodiscard]] const void* TaskToken() noexcept
{
	static const void* const Cached = GetMetaData().Find(KTaskProtocol, TTaskType::StaticName());
	return Cached;
}

/// @brief Strips the parentheses a shape's PARAMETER LIST is written in (see
///        `MAHO_DECLARE_TASK_METHOD_OVERRIDE`): the preprocessor only sees a comma-free argument when the
///        list is parenthesized, and the C++ parser must then see the parameters themselves, not the
///        parentheses around them.
///
/// Variadic on purpose -- the argument it is given is exactly a list of the method's parameters, so a
/// non-variadic form would be split by the very comma the parentheses are there to hide.
/// @param T The parenthesized parameter list.
#define MAHO_TASK_UNPAREN_IMPL(...) __VA_ARGS__
/// @brief `MAHO_TASK_UNPAREN_IMPL` applied to a parenthesized parameter list (the spelling callers write).
/// @param T The parenthesized parameter list (`(FContext&)`).
#define MAHO_TASK_UNPAREN(T) MAHO_TASK_UNPAREN_IMPL T

/// @brief Token pasting in two steps, so an argument is EXPANDED before it is pasted (the one-step form
///        would paste the argument's own text). This is how a task's name is derived from the method name:
///        `I` + `Tick`.
/// @param A The prefix (a bare token).
/// @param B The token to append (macro-expanded first).
#define MAHO_TASK_JOIN_IMPL(A, B) A##B
/// @brief `MAHO_TASK_JOIN_IMPL` applied to a pair of tokens (the spelling callers write).
/// @param A The prefix (a bare token).
/// @param B The token to append (macro-expanded first).
#define MAHO_TASK_JOIN(A, B) MAHO_TASK_JOIN_IMPL(A, B)

/// @brief Stringizes the EXPANDED form of an argument (the two-step form: the one-step one would stringize the
///        argument's own text, not what the macros turn it into).
/// @param X The tokens to stringize.
#define MAHO_TASK_STRINGIZE(X) MAHO_TASK_STRINGIZE_IMPL(X)

/// @brief The implementation half of `MAHO_TASK_STRINGIZE`.
/// @param X The expanded tokens.
#define MAHO_TASK_STRINGIZE_IMPL(X) #X

/// @brief The token a task is named by, derived from the METHOD it is declared for: `I` + the method --
///        `Tick` gives `ITick`, `Execute` gives `IExecute`.
///
/// The name is the interface's because the type IS the interface (each declared shape is one of its pure
/// virtuals). It is unqualified on purpose -- a namespace cannot be derived from a method name -- so a task,
/// its owners and its bindings are declared in ONE namespace: the layer's own (see the note at the top of
/// this file; the engine's stage interfaces live in `Maho`, a layer's tasks do not).
/// @param Method The method name the task is declared for.
#define MAHO_TASK_NAME(Method) MAHO_TASK_JOIN(I, Method)

/// @brief Opens a task declaration for a FUNCTION: the task's identity is derived from the method name
///        (`MAHO_BEGIN_DECLARE_TASK(Tick)` declares `ITick`, `Execute` gives `IExecute`), so declaring a task
///        reads as what it is -- the interface AND the metadata FOR that method.
///
/// The struct is left OPEN -- `MAHO_DECLARE_TASK_METHOD_OVERRIDE` adds one shape per parameter list and
/// `MAHO_END_DECLARE_TASK` closes it -- because a shape is a MEMBER, and that is what lets a declaration be
/// written inside a type at all (an explicit specialization cannot).
///
/// The type is ABSTRACT on purpose: every shape contributes a pure virtual, so an owner says "I implement
/// this task" by inheriting the type and overriding each shape it declared -- and a shape left out is a
/// compile error at the owner, not a silent no-op at the call.
///
/// The single place the method name is turned into a CALL is the private `Invoke` below: it is a pack, so any
/// declared shape can forward through it, and it is private, so the only way in is one of the `Run` overloads
/// the shapes declare.
/// @param Method The method an owner implements -- one name for the whole task, and the source of its identity.
#define MAHO_BEGIN_DECLARE_TASK(Method)                                                                  \
	struct MAHO_TASK_NAME(Method)                                                                        \
	{                                                                                                    \
		/** @brief The task's identity (a literal: stable, readable, RTTI-free -- and the same rule the     \
		 *  type's name comes from, so the two cannot drift). */                                          \
		[[nodiscard]] static constexpr std::string_view StaticName() noexcept                             \
		{ return MAHO_TASK_STRINGIZE(MAHO_TASK_NAME(Method)); }                                          \
                                                                                                         \
		/** @brief The method every overload of this task is called through: that ONE name is what makes \
		 *  them overloads of one task (and it is what the task's protocol row files). */                \
		[[nodiscard]] static constexpr std::string_view MethodName() noexcept { return #Method; }        \
                                                                                                         \
		/** @brief The task's OWN type, so a shape declared below can name the task it belongs to: the     \
		 *  method name is the ONE token that cannot be spelled from a signature, and a shape's identity   \
		 *  must not depend on it. */                                                                    \
		using FTask = MAHO_TASK_NAME(Method);                                                             \
                                                                                                         \
		/** @brief The interface's destructor: the type declares virtuals (one per shape, below), so it    \
		 *  needs one -- and an owner destroyed through this base is destroyed correctly. */             \
		virtual ~MAHO_TASK_NAME(Method)() = default;                                                      \
                                                                                                         \
		/** @brief ONE shape of this method, keyed by its SIGNATURE -- a shape's identity IS the signature,  \
		 *  so nothing about it is written twice: `FMethod<void(int&, float)>`. Declared here, specialized  \
		 *  in this same class by `MAHO_DECLARE_TASK_METHOD_OVERRIDE` (a member template, which is what    \
		 *  lets the specialization live inside the type). The primary is COMPLETE and answers `bShape ==  \
		 *  false`, which is what makes "is this one of MY shapes?" a question a concept can ask without    \
		 *  touching a type that was never declared. */                                                    \
		template <typename TSignature> struct FMethod { static constexpr bool bShape = false; };           \
                                                                                                         \
		/** @brief Files the task's own protocol row, once, when this type is instantiated (see            \
		 *  `KTaskProtocol`): a dump can say what the task IS without knowing any of its overloads. */    \
		inline static const ::Maho::Core::FTaskProtocolRegistrar Registration{ StaticName(), MethodName() }; \
                                                                                                         \
	private:                                                                                             \
		/** @brief Runs the method on an owner -- the ONE place the method name becomes a call. The entries'  \
		 *  `Run` overloads are the interface; this is what they forward to (any shape, one pack).         \
		 *  @param Owner The object implementing the overload.                                           \
		 *  @param Args The contexts of this run. */                                                     \
		template <typename TOwner, typename... TArgs>                                                   \
		static void Invoke(TOwner& Owner, TArgs&... Args) { Owner.Method(Args...); }                     \
                                                                                                         \
	public:

/// @brief Declares ONE shape of the method being declared: the pure virtual an owner overrides, the `Run`
///        overload that is the only way to reach it, and the shape type a builder names.
///
/// Nothing about the shape is named by hand: its identity is its SIGNATURE (`ITick::FMethod<void(int&, float)>`),
/// which the compiler composes from what is written, and it is simultaneously the contract (`FSignature` /
/// `FContexts`) and the handle a builder feeds the ledger with --
/// `Ledger.Record<ITick::FMethod<void(int&, float)>>(Key)`. Its access rows are keyed by
/// `ITick` + the signature, so two shapes (or two tasks) never share a key by accident.
///
/// The virtual is what makes the task an INTERFACE: an owner inherits the task type and overrides the shape,
/// so "may use this task" is a compiler check at the owner -- and a declared shape it leaves out keeps the
/// owner abstract, which is the error you want at the place the omission is.
///
/// The `Run` it declares is a pack CONSTRAINTED to this shape's context types: the parameter list stays the
/// compiler's (so the arguments are forwardable without the caller naming them), while the shape is fixed --
/// a call whose argument types no shape declared is not a viable overload at all, which is what makes the
/// declared set the interface.
/// @param Method The method the shape's virtual is named after (one macro carries no state, so this is the
///        one token the parameter list cannot imply).
/// @param Signature The method's PARAMETER LIST, ALWAYS in parentheses -- `(FContext&)`,
///        `(FContext&, float)`: the parentheses are what keeps a comma out of the macro's argument list
///        (see `TTaskSignature`), and the same rule then holds for one parameter and for several.
/// @note A shape declares NO accesses: what memory a node touches belongs to the IMPLEMENTATION, so it is the
///       BINDING (owner + task + shape) that declares it -- see `MAHO_DECLARE_TASK_BINDING`.
#define MAHO_DECLARE_TASK_METHOD_OVERRIDE(Method, Signature)                                             \
	/** @brief This shape, as the interface an owner implements: the declared parameter list, pure (an     \
	 *  owner that inherits the task must override every shape it declares, or it stays abstract). */      \
	virtual void Method(MAHO_TASK_UNPAREN(Signature)) = 0;                                                \
                                                                                                         \
	/** @brief Reaches this shape, and only this shape: the declared contexts, resolved per OWNER type.    \
	 *  @param Owner The object implementing it.                                                          \
	 *  @param Args The contexts of this run. */                                                          \
	template <typename TOwner, typename... TArgs>                                                        \
		requires std::is_same_v<::Maho::TTypeList<std::remove_reference_t<TArgs>...>,                    \
			typename ::Maho::Core::TTaskSignature<void (MAHO_TASK_UNPAREN(Signature))>::FNormalized>     \
	static void Run(TOwner& Owner, TArgs&... Args) { Invoke(Owner, Args...); }                            \
                                                                                                         \
	/** One shape, keyed by its SIGNATURE: the contract of a call, and the handle a builder names. (What   \
	 *  it touches is the binding's business -- two owners implementing this signature may touch           \
	 *  different memory.) */                                                                              \
	template <>                                                                                           \
	struct FMethod<void (MAHO_TASK_UNPAREN(Signature))>                                                   \
	{                                                                                                     \
		/** @brief Whether this is a declared shape (see the primary: it answers false). */                \
		static constexpr bool bShape = true;                                                              \
                                                                                                         \
		/** @brief The signature, as derived from the parameter list (the contract, readable in a dump). */ \
		using FSignature = void (MAHO_TASK_UNPAREN(Signature));                                          \
                                                                                                         \
		/** @brief The contexts a run of this shape is given (see `TTaskSignature`). */                    \
		using FContexts = typename ::Maho::Core::TTaskSignature<void (MAHO_TASK_UNPAREN(Signature))>::FContexts; \
	}

/// @brief Closes a task declaration, checking that it is the task the declaration was opened for. The
///        protocol row was already filed by the static member `MAHO_BEGIN_DECLARE_TASK` declares.
/// @param Method The method the task was opened for (named exactly as at `MAHO_BEGIN_DECLARE_TASK`).
#define MAHO_END_DECLARE_TASK(Method)                                                                    \
	};                                                                                                   \
	static_assert(MAHO_TASK_NAME(Method)::MethodName() == #Method,                                        \
		"the task closed here is not the one this declaration opened");
}
}

