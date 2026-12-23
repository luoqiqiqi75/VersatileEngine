// command.h - Proc, Command instance and command factory helpers
#pragma once

#include "factory.h"
#include "loop.h"
#include "data.h"
#include "var.h"

#include <limits>
#include <ostream>

namespace ve {

struct Result
{
    enum Code : int {
        SUCCESS         = 0,
        FAILED          = -1,
        ACCEPTED        = 1
    };

    Result() = default;
    Result(const int c, std::string m = {}) : _code(c), _message(std::move(m)) {}
    Result(const Result& o) : _code(o.code()), _message(o._message) {}
    Result(Result&& o) noexcept : _code(o.code()), _message(std::move(o._message)) {}
    Result& operator=(const Result& o) { _code = o.code(); _message = o._message; return *this; }
    Result& operator=(Result&& o) noexcept { _code = o.code(); _message = std::move(o._message); return *this; }

    int code() const { return _code; }
    // rvalue overload returns by value: result().message() on a temporary
    // would otherwise hand out a reference into a destroyed Result
    const std::string& message() const& { return _message; }
    std::string message() && { return std::move(_message); }

    void setCode(int c) { _code = c; }
    template<typename E> std::enable_if_t<std::is_enum_v<E>> setCode(E ec) { setCode(static_cast<int>(ec)); }
    Result& operator+=(const Result& other);

    bool isSuccess() const { return code() == SUCCESS; }
    bool isError() const { return code() < 0; }
    bool isAccepted() const { return code() > 0; }
    explicit operator bool() const { return isSuccess(); }

    static Result ok() { return {SUCCESS}; }
    static Result fail(std::string message = {}) { return {FAILED, std::move(message)}; }
    static Result fail(int c, std::string message = {}) { return {c, std::move(message)}; }
    static Result accept(std::string message = {}) { return {ACCEPTED, std::move(message)}; }
    static Result accept(int c, std::string message = {}) { return {c < 0 ? -c : c, std::move(message)}; }

    template<typename E> static std::enable_if_t<std::is_enum_v<E>, Result> fail(E ec, std::string message = {})
    { return fail(static_cast<int>(ec), std::move(message)); }
    template<typename E> static std::enable_if_t<std::is_enum_v<E>, Result> accept(E ec, std::string message = {})
    { return accept(static_cast<int>(ec), std::move(message)); }

private:
    std::atomic<int> _code{FAILED};
    std::string      _message;
};

inline Result operator+(const Result& lhs, const Result& rhs)
{
    const bool err = lhs.isError() || rhs.isError();
    const long long lhs_code = lhs.code();
    const long long rhs_code = rhs.code();
    const long long sum = (lhs_code < 0 ? -lhs_code : lhs_code)
        + (rhs_code < 0 ? -rhs_code : rhs_code);
    int code;
    if (err) {
        const long long max_error_code = static_cast<long long>(std::numeric_limits<int>::max()) + 1;
        code = sum >= max_error_code ? std::numeric_limits<int>::min() : -static_cast<int>(sum);
    } else {
        code = sum > std::numeric_limits<int>::max()
            ? std::numeric_limits<int>::max() : static_cast<int>(sum);
    }
    std::string message = lhs.message();
    if (!rhs.message().empty()) {
        if (!message.empty()) message += ',';
        message += rhs.message();
    }
    return {code, std::move(message)};
}

inline Result& Result::operator+=(const Result& other)
{
    *this = *this + other;
    return *this;
}

inline std::ostream& operator<<(std::ostream& os, const Result& result)
{
    const int code = result.code();
    const char* status = code < 0 ? "failed" : (code > 0 ? "accepted" : "success");
    os << "Result{" << status << ", code=" << code;
    if (!result.message().empty()) os << ", message=\n" << result.message();
    return os << '}';
}

namespace convert
{

// Result <-> Data protocol: { code: int, message: string }.
inline bool parse(const Result& from, Data& to)
{
    to.set("code", from.code());
    to.set("message", from.message());
    return true;
}

inline bool parse(const Result& from, Data* to)
{
    return to && parse(from, *to);
}

inline bool parse(const Data& from, Result& to)
{
    to = Result(from.get("code").toInt(Result::FAILED),
                from.get("message").toString());
    return true;
}

inline bool parse(const Data* from, Result& to)
{
    return from && parse(*from, to);
}

inline bool parse(Data* from, Result& to)
{
    return parse(static_cast<const Data*>(from), to);
}

} // namespace convert

using Proc = std::function<Result(Data* ctx, Data* in, Data* out)>;

namespace convert
{

namespace detail {

// Generic callable -> Proc (the same indexed unpack as Var::wrapCallableIndexed):
// in is exported once as VarS and treated as the argument list — arg I comes
// from args[I].as<ArgT>(). The return value, unless Result/void, is imported
// onto out as VarS; the Proc's own Result is always ok.
template<typename F, std::size_t... I>
inline Proc wrapProc(F f, std::index_sequence<I...>)
{
    using T = basic::FnTraits<std::decay_t<F>>;
    using Ret = typename T::RetT;
    static_assert((!std::is_same_v<basic::_t_bare<typename T::template ArgAt<I>>, Data> && ...),
        "Data* args must be Result(Data* ctx), Result(Data* in, Data* out) or Result(Data*, Data*, Data*)");
    return [f = std::move(f)] (Data*, Data* in, Data* out) -> Result {
        [[maybe_unused]] Var args;
        if constexpr (sizeof...(I) > 0) args = schema::fromData<schema::VarS>(in);
        if constexpr (std::is_void_v<Ret>) {
            f(args[I].template as<std::decay_t<typename T::template ArgAt<I>>>()...);
            return Result::ok();
        } else if constexpr (std::is_same_v<Ret, Result>) {
            return f(args[I].template as<std::decay_t<typename T::template ArgAt<I>>>()...);
        } else {
            schema::toData<schema::VarS>(out, Var(f(args[I].template as<std::decay_t<typename T::template ArgAt<I>>>()...)));
            return Result::ok();
        }
    };
}

} // namespace detail

// Any callable -> Proc, dispatched on its real signature via FnTraits.
//   Result(Data*, Data*, Data*)   already a Proc, assigned as-is
//   Result(Data* in, Data* out)   Proc without ctx
//   Result(Data* in)              Proc with in only (ctx/out ignored)
//   Result()                      Proc with nothing
//   anything else                 args unpacked from in (VarS list, arg I =
//                                 args[I].as<ArgT>()); a non-Result return is
//                                 imported onto out as VarS, Result is ok.
//   e.g. [](int a, int b) { return a + b; }   reads in/0 + in/1, writes out
template<typename F, std::enable_if_t<basic::Meta<std::decay_t<F>>::is_callable
    && !std::is_member_function_pointer_v<std::decay_t<F>>, int> = 0>
inline bool parse(F f, Proc& p)
{
    using T = basic::FnTraits<std::decay_t<F>>;
    constexpr bool is_ret_result = std::is_same_v<typename T::RetT, Result>;
    using ArgsT = typename T::ArgsTuple;
    constexpr bool is_args_n1 = std::is_same_v<ArgsT, std::tuple<Data*>>;
    constexpr bool is_args_n2 = std::is_same_v<ArgsT, std::tuple<Data*, Data*>>;
    constexpr bool is_args_n3 = std::is_same_v<ArgsT, std::tuple<Data*, Data*, Data*>>;

    if constexpr (is_ret_result && is_args_n3) {
        p = std::move(f); // Result(Data* ctx_d, Data* in_d, Data* out_d)
    } else if constexpr (is_ret_result && is_args_n2) {
        p = [f = std::move(f)] (Data*, Data* in_d, Data* out_d) -> Result { return f(in_d, out_d); }; // Result(Data* in_d, Data* out_d)
    } else if constexpr (is_ret_result && is_args_n1) {
        p = [f = std::move(f)] (Data*, Data* in_d, Data*) -> Result { return f(in_d); }; // Result(Data* in_d)
    } else if constexpr (is_ret_result && T::ArgCnt == 0) {
        p = [f = std::move(f)] (Data*, Data*, Data*) -> Result { return f(); }; // Result()
    } else {
        p = detail::wrapProc(std::move(f), std::make_index_sequence<T::ArgCnt>{});
    }
    return true;
}

}

class VE_API Command : public DataRef
{
public:
    using Callback = std::function<void(Command&)>;

public:
    explicit Command(Data* factory_d, Data* ctx_d = nullptr, Data* in_d = nullptr, Data* out_d = nullptr);
    ~Command();

    Data* data() const { return node(); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) const { return node(key, path_sep, key_sep); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) { return node(key, path_sep, key_sep); }

    Data* contextData() const;
    Data* inputData() const;
    Data* outputData() const;
    Command& setContextDatas(Data* ctx_d, Data* in_d, Data* out_d);

    bool valid() const;

    Command& run();

    Loop* loop() const;
    void setLoop(Loop* l);

    Result result() const;

    void call(Callback cb, Loop* cb_loop = nullptr) const;

public:
    template<typename SchemaS = schema::VarS, typename... Args>
    bool input(Args&&... args) { return schema::toData<SchemaS>(inputData(), std::forward<Args>(args)...); }
    template<typename SchemaS = schema::VarS, typename... Args>
    bool input(const std::string& path, Args&&... args) { return schema::toData<SchemaS>(inputData()->at(path), std::forward<Args>(args)...); }

private:
    VE_DECLARE_SHARED_PRIVATE
};

namespace command {

VE_API Factory& factory();

// Register any callable: plain functions/lambdas are adapted to Proc via
// convert::parse(F, Proc&) above (Proc-shaped callables pass straight through).
// An optional description is stored at instruction/description on the registered node.
template<typename F>
inline Data* reg(Factory& f, const std::string& key, F&& fn, const std::string& description = {}, Loop* lr = nullptr)
{
    Proc p;
    convert::parse(std::forward<F>(fn), p);
    Data* n = f.reg(key, Var::callable(std::move(p)), lr);
    if (n && !description.empty()) n->at("instruction/description")->set(description);
    return n;
}
template<typename F>
inline Data* reg(const std::string& key, F&& fn, const std::string& description = {}, Loop* lr = nullptr)
{
    return reg(factory(), key, std::forward<F>(fn), description, lr);
}

inline Command create(const Factory& factory, const std::string& key, Data* ctx = nullptr, Data* in = nullptr, Data* out = nullptr)
{ return Command(factory.data(key, VE_FACTORY_KEY_SEP), ctx, in, out); }
inline Command create(const std::string& key, Data* ctx = nullptr, Data* in = nullptr, Data* out = nullptr)
{ return create(factory(), key, ctx, in, out); }

// instruction subtree (<key>/instruction) — description, usage, input_schema, output_schema
inline Data* instruction(const Factory& f, const std::string& key)
{ auto f_d = f.data(key, VE_FACTORY_KEY_SEP); return f_d ? f_d->find("instruction") : nullptr; }
inline Data* instruction(const std::string& key) { return instruction(factory(), key); }

// One-line description from instruction/description
VE_API std::string description(const Factory& f, const std::string& key);
inline std::string description(const std::string& key) { return description(factory(), key); }

// Terminal usage line: explicit instruction/usage, else synthesized from input_schema
VE_API std::string usage(const Factory& f, const std::string& key);
inline std::string usage(const std::string& key) { return usage(factory(), key); }

// Bind CLI token list to input node via instruction/input_schema
VE_API bool bind(const Factory& f, const std::string& key, const Strings& tokens, Data* in, std::string* err = nullptr);

// Bind JSON body string to input node
VE_API bool bindJson(const std::string& json, Data* in, std::string* err = nullptr);

// Resolve local JSON Schema $ref (#/definitions/...).
// Returns the definition node when ref is local and found; otherwise returns schema.
// Concrete schemas that already expose properties win over a sibling $ref.
VE_API Data* resolveSchema(Data* schema, Data* root, int depth = 8);

// Effective input/output schema for a command (follows $ref against factory root)
VE_API Data* inputSchema(const Factory& f, const std::string& key);
inline Data* inputSchema(const std::string& key) { return inputSchema(factory(), key); }
VE_API Data* outputSchema(const Factory& f, const std::string& key);
inline Data* outputSchema(const std::string& key) { return outputSchema(factory(), key); }

// In-place expand input_schema/output_schema $ref under node (e.g. describe copy)
VE_API void resolveSchemas(Data* d, Data* root, int depth = 8);

} // namespace command

} // namespace ve
