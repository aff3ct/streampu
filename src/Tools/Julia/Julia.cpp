#ifdef SPU_JULIA

#include <csignal>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>

#include "Tools/Exception/invalid_argument/invalid_argument.hpp"
#include "Tools/Exception/julia_error/julia_error.hpp"
#include "Tools/Exception/runtime_error/runtime_error.hpp"
#include "Tools/Julia/Julia.hpp"
#include "Tools/Julia/Ref_keeper.hpp"

namespace spu
{
namespace tools
{

static const char* julia_bootstrap_code = R"""(
module StreamPU
  # Create a boxed mutable reference cell initialized to nothing.
  # This cell is rooted in the thread's GC frame (Ref_keeper) to safely hold
  # temporary values and return results across C++/Julia boundaries.
  function mk_ref()
    return Ref{Any}(nothing)
  end

  # Assign a value into an existing reference cell.
  # Ensures the assigned value is immediately rooted and protected from GC.
  function assign(ref::Ref{Any}, v)
    ref[] = v
  end

  # Dereference a reference cell to retrieve the underlying stored value.
  function unref(ref::Ref{Any})
    return ref[]
  end

  # Call a Julia function and immediately store the returned value into ref[]
  # before returning control to C++.
  # This guarantees that the result is rooted in the GC frame before any subsequent
  # GC sweep can collect it.
  function call(ref::Ref{Any}, f::Function, args...)
    ref[] = f(args...)
    return ref[]
  end

  # Evaluate a string representation of Julia code (passed as Char array).
  # Used by Ref_keeper::eval() to parse and execute dynamic code expressions.
  function myeval(array::Array{Char, 1})
    str = String(array)
    return eval(Meta.parse(str))
  end

  # Safe invocation of Julia functions with in-engine exception handling.
  # Native C API calls (jl_call) do not automatically propagate Julia exceptions to C++.
  # safe_call executes f(args...) in a try/catch block, formats the full backtrace
  # on failure, and stores the tuple (result, exception_occurred, exception, backtrace)
  # into ref[]. C++ inspects this tuple and throws a spu::tools::julia_error if needed.
  function safe_call(ref::Ref{Any}, f::Function, args...)
    res::Any = undef
    backtrace::String = ""
    exception_occurred::Bool = false
    exception::Union{Exception, UndefInitializer} = undef
    try
      res = f(args...)
    catch e
      exception = e
      backtrace = sprint(Base.showerror, exception, catch_backtrace())
      exception_occurred = true
    end
    ref[] = (res, exception_occurred, exception, backtrace)
    return ref[]
  end

  # --------------------------------------------------------------------------------------------------------------
  # Allocation check of the codelets
  # --------------------------------------------------------------------------------------------------------------
  # A codelet that allocates on the Julia heap eventually triggers the garbage collector, and a collection stops
  # every thread that runs Julia code. When the AllocCheck.jl package is installed, the trampoline of a codelet is
  # analyzed statically when it is compiled, for the exact argument types the codelet is bound with. An empty report
  # is a proof (for these types, exception paths excluded) that the codelet never allocates. The analysis is
  # conservative: a guarded path that is never taken in steady state is reported too (see `gc_stats` to count what
  # the collector really did).

  struct AllocReport
    name::String          # codelet (Julia function)
    signature::String     # types of the sockets and of the forwarded objects the codelet is bound with
    n_alloc::Int          # heap allocations
    n_dispatch::Int       # dynamic dispatches (the target is unknown: it may allocate)
    n_runtime::Int        # calls into the Julia runtime that may allocate
    sites::Vector{String} # one line per site: what, in which function, at which line
  end

  alloc_free(r::AllocReport) = r.n_alloc + r.n_dispatch + r.n_runtime == 0

  function show_report(io::IO, r::AllocReport, max_sites::Int = typemax(Int))
    if alloc_free(r)
      print(io, "Julia codelet '", r.name, "' is allocation-free: it never triggers the garbage collector.")
      return nothing
    end
    print(io, "Julia codelet '", r.name, "' may allocate (", r.n_alloc, " allocation(s), ", r.n_dispatch,
          " dynamic dispatch(es), ", r.n_runtime, " runtime call(s)): a collection stops every thread that runs ",
          "Julia code.")
    for i in 1:min(length(r.sites), max_sites)
      print(io, "\n    ", r.sites[i])
    end
    if length(r.sites) > max_sites
      print(io, "\n    ... and ", length(r.sites) - max_sites, " more ('StreamPU.check_allocs()' lists them all)")
    end
    return nothing
  end

  Base.show(io::IO, r::AllocReport) = show_report(io, r)

  # `:off` (never), `:safe` (codelets of the modules in safe mode, default) or `:all` (every codelet).
  const ALLOC_CHECK_MODE = Ref{Symbol}(:safe)
  const ALLOC_CHECKER = Ref{Any}(nothing)      # `AllocCheck.check_allocs`, `false` if AllocCheck.jl cannot be loaded
  const ALLOC_NOTICE = Ref{Bool}(false)        # the "not installed" notice is given once
  const ALLOC_KEYS = Any[]                     # signatures `(FType, T1, ..., TK)` in compilation order
  const ALLOC_TRAMPOLINES = Dict{Any, Any}()   # signature => trampoline (the function that is analyzed)
  const ALLOC_REPORTS = Dict{Any, AllocReport}()
  # Calls into the Julia runtime that AllocCheck.jl reports although they never allocate (`time_ns()` is `jl_hrtime`).
  const ALLOC_FREE_RUNTIME_CALLS = ("jl_hrtime",)

  """
      set_alloc_check(mode)

  Select the codelets that are checked when they are compiled: `:off` (none), `:safe` (those of the modules in safe
  mode, default) or `:all`. The `SPU_JL_ALLOC_CHECK` environment variable sets the initial mode.
  """
  function set_alloc_check(mode)
    m = Symbol(lowercase(string(mode)))
    m = m === Symbol("0") ? :off : m === Symbol("1") ? :safe : m
    m in (:off, :safe, :all) || throw(ArgumentError("unknown allocation check mode '$mode' (off, safe or all)"))
    ALLOC_CHECK_MODE[] = m
    return nothing
  end

  if haskey(ENV, "SPU_JL_ALLOC_CHECK")
    try
      set_alloc_check(ENV["SPU_JL_ALLOC_CHECK"])
    catch
    end
  end

  function alloc_checker()
    if ALLOC_CHECKER[] === nothing
      ALLOC_CHECKER[] = try
        Base.invokelatest(getfield, Base.require(Main, :AllocCheck), :check_allocs)
      catch
        false
      end
    end
    return ALLOC_CHECKER[]
  end

  function alloc_frame(what::String, fr)::String
    file = basename(string(fr.file))
    # a codelet evaluated from a string has no file name, only a function and a line
    return file == "none" ? string(what, " in ", fr.func, ", line ", fr.line) :
                            string(what, " in ", fr.func, " (", file, ":", fr.line, ")")
  end

  function alloc_site(e)::String
    kind = nameof(typeof(e))
    what = kind === :AllocationSite ? string("allocation of ", e.type) :
           kind === :DynamicDispatch ? string("dynamic dispatch", e.fname === nothing ? "" : string(" to ", e.fname)) :
           kind === :AllocatingRuntimeCall ? string("runtime call ", e.name) : string(kind)
    bt = e.backtrace
    # innermost frame of the user code (neither Base nor the trampoline): the line to fix
    for fr in bt
      file = string(fr.file)
      (isabspath(file) || basename(file) == "none") || continue
      startswith(string(fr.func), "_spu_trampoline_") && continue
      return alloc_frame(what, fr)
    end
    return isempty(bt) ? what : alloc_frame(what, bt[1])
  end

  # Name of the codelet of a signature: the function, or the type of the callable object (closure, callable struct).
  alloc_name(key)::String = isdefined(key[1], :instance) ? string(key[1].instance) : string(key[1])

  function alloc_check_signature(key)::AllocReport
    r = get(ALLOC_REPORTS, key, nothing)
    r === nothing || return r
    checker = alloc_checker()
    checker === false && error("the AllocCheck.jl package cannot be loaded")
    name = alloc_name(key)
    errs = Base.invokelatest(checker, ALLOC_TRAMPOLINES[key], (key..., UInt32, UInt32))
    errs = filter(e -> !(nameof(typeof(e)) === :AllocatingRuntimeCall && string(e.name) in ALLOC_FREE_RUNTIME_CALLS),
                  collect(Any, errs))
    kinds = Symbol[nameof(typeof(e)) for e in errs]
    r = AllocReport(name, join(String[string(T) for T in key[2:end]], ", "),
                    count(==(:AllocationSite), kinds), count(==(:DynamicDispatch), kinds),
                    count(==(:AllocatingRuntimeCall), kinds), unique(String[alloc_site(e) for e in errs]))
    ALLOC_REPORTS[key] = r
    return r
  end

  # Called by the trampoline factory each time a codelet is bound to a trampoline (`trampoline === nothing` when it
  # comes from the cache). Returns the message to print, empty if there is nothing to say. Never throws.
  function alloc_check_trampoline(key, trampoline, safe::Bool)::String
    try
      if trampoline !== nothing && !haskey(ALLOC_TRAMPOLINES, key)
        ALLOC_TRAMPOLINES[key] = trampoline
        push!(ALLOC_KEYS, key)
      end
      mode = ALLOC_CHECK_MODE[]
      (mode === :all || (mode === :safe && safe)) || return ""
      (haskey(ALLOC_TRAMPOLINES, key) && !haskey(ALLOC_REPORTS, key)) || return ""
      if alloc_checker() === false
        ALLOC_NOTICE[] && return ""
        ALLOC_NOTICE[] = true
        return string("Julia codelets are not checked for heap allocations: the AllocCheck.jl package is not ",
                      "installed (to install it: julia -e 'using Pkg; Pkg.add(\"AllocCheck\")', to silence this ",
                      "message: SPU_JL_ALLOC_CHECK=off).")
      end
      r = alloc_check_signature(key)
      return alloc_free(r) ? "" : sprint(show_report, r, 8)
    catch e
      return string("The allocation check of a Julia codelet failed: ", sprint(showerror, e))
    end
  end

  """
      alloc_reports(name = "") -> Vector{AllocReport}

  Check the codelets compiled so far (a codelet is compiled at its first execution), whatever the safety of their
  module, and return the reports: every codelet if `name` is empty, otherwise the codelets named `name` (one report
  per combination of argument types the codelet is bound with). Throws if AllocCheck.jl cannot be loaded or if no
  compiled codelet has this name. Not thread-safe: call it while no sequence is running.
  """
  function alloc_reports(name::AbstractString = "")
    keys = isempty(name) ? ALLOC_KEYS :
           filter(key -> (n = alloc_name(key); n == name || endswith(n, string(".", name))), ALLOC_KEYS)
    if !isempty(name) && isempty(keys)
      error("no compiled Julia codelet is named '$name' (a codelet is compiled at its first execution)")
    end
    return AllocReport[alloc_check_signature(key) for key in keys]
  end

  """
      check_allocs(name = "", io = stdout) -> Int

  Print the report of the codelets compiled so far (every codelet if `name` is empty, otherwise the codelets named
  `name`) and return the number of codelets that may allocate.
  """
  function check_allocs(name::AbstractString = "", io::IO = stdout)::Int
    reports = alloc_reports(name)
    isempty(reports) && println(io, "No Julia codelet has been compiled yet (it is at its first execution).")
    foreach(r -> println(io, r), reports)
    return count(!alloc_free, reports)
  end

  check_allocs(io::IO) = check_allocs("", io)

  # C++ entry point of `check_allocs`: `(number of codelets that may allocate, report)`, or `(-1, error message)`.
  function check_allocs_text(name::String)::Tuple{Int64, String}
    try
      io = IOBuffer()
      n = check_allocs(name, io)
      return (Int64(n), String(take!(io)))
    catch e
      return (Int64(-1), sprint(showerror, e))
    end
  end

  # --------------------------------------------------------------------------------------------------------------
  # Activity of the garbage collector
  # --------------------------------------------------------------------------------------------------------------
  const GC_ORIGIN = Ref{Base.GC_Num}(Base.gc_num())

  """
      gc_stats() -> (collections, full_collections, pause_ns, allocated_bytes)

  Activity of the garbage collector since the runtime was started, all threads included. Subtract two snapshots to
  know what the collector did in between.
  """
  function gc_stats()
    d = Base.GC_Diff(Base.gc_num(), GC_ORIGIN[])
    return (collections = Int64(d.pause), full_collections = Int64(d.full_sweep), pause_ns = Int64(d.total_time),
            allocated_bytes = Int64(d.allocd))
  end

  # C++ entry point of `gc_stats`.
  function gc_stats(raw_out::Ptr{Cvoid})::Nothing
    out = Ptr{Int64}(raw_out)
    s = gc_stats()
    unsafe_store!(out, s.collections, 1)
    unsafe_store!(out, s.full_collections, 2)
    unsafe_store!(out, s.pause_ns, 3)
    unsafe_store!(out, s.allocated_bytes, 4)
    return nothing
  end
end
)""";

jl_module_t* Julia::module = nullptr;
jl_function_t* Julia::assign_func = nullptr;
jl_function_t* Julia::eval_func = nullptr;
jl_function_t* Julia::unref_func = nullptr;
jl_function_t* Julia::safe_call_func = nullptr;
jl_function_t* Julia::mk_ref_func = nullptr;
jl_function_t* Julia::call_func_handle = nullptr;
bool Julia::is_initialized = false;
size_t Julia::n_proxies_init = 256;

static std::mutex julia_eval_mutex;

void
Julia::init(const uint64_t n_proxies_init)
{
    if (Julia::is_initialized) return;

    Julia::n_proxies_init = n_proxies_init;

    // Preserve any pre-existing SIGINT handler (e.g. spu::tools::Signal_handler) across jl_init(),
    // which otherwise overwrites SIGINT with Julia's internal signal handler.
#if defined(_WIN64) || defined(_WIN32)
    void (*prev_sigint)(int) = SIG_DFL;
    const bool restore_sigint = !jl_is_initialized();
    if (restore_sigint) prev_sigint = signal(SIGINT, SIG_DFL);
#else
    struct sigaction prev_sigint = {};
    const bool restore_sigint = !jl_is_initialized() && (sigaction(SIGINT, nullptr, &prev_sigint) == 0);
#endif

    if (!jl_is_initialized())
    {
        jl_init();
    }

    std::lock_guard<std::mutex> lock(julia_eval_mutex);
    (void)jl_eval_string(julia_bootstrap_code);
    Julia::module = (jl_module_t*)jl_eval_string("return StreamPU");
    Julia::assign_func = jl_get_function(Julia::module, "assign");
    Julia::eval_func = jl_get_function(Julia::module, "myeval");
    Julia::unref_func = jl_get_function(Julia::module, "unref");
    Julia::safe_call_func = jl_get_function(Julia::module, "safe_call");
    Julia::mk_ref_func = jl_get_function(Julia::module, "mk_ref");
    Julia::call_func_handle = jl_get_function(Julia::module, "call");

    Ref_keeper::init(n_proxies_init);

#if defined(_WIN64) || defined(_WIN32)
    if (restore_sigint && prev_sigint != SIG_ERR && prev_sigint != SIG_DFL && prev_sigint != SIG_IGN)
        signal(SIGINT, prev_sigint);
#else
    if (restore_sigint && prev_sigint.sa_handler != SIG_DFL && prev_sigint.sa_handler != SIG_IGN)
        sigaction(SIGINT, &prev_sigint, nullptr);
#endif

    Julia::is_initialized = true;
}

void
Julia::exit(const int status)
{
    if (jl_is_initialized())
    {
        jl_atexit_hook(status);
        Julia::is_initialized = false;
        Julia::module = nullptr;
    }
}

bool
Julia::is_init()
{
    return Julia::is_initialized;
}

size_t
Julia::get_n_proxies_init()
{
    return Julia::n_proxies_init;
}

size_t
Julia::get_n_proxies()
{
    return Ref_keeper::get()->get_size();
}

jl_module_t*
Julia::get_module()
{
    return Julia::module;
}

jl_function_t*
Julia::get_assign()
{
    return Julia::assign_func;
}

jl_function_t*
Julia::get_eval()
{
    return Julia::eval_func;
}

jl_function_t*
Julia::get_unref()
{
    return Julia::unref_func;
}

jl_value_t*
Julia::unref(jl_value_t* ref)
{
    return jl_call1(Julia::unref_func, ref);
}

jl_function_t*
Julia::get_safe_call()
{
    return Julia::safe_call_func;
}

jl_function_t*
Julia::get_mk_ref()
{
    return Julia::mk_ref_func;
}

jl_function_t*
Julia::get_call()
{
    return Julia::call_func_handle;
}

jl_value_t*
Julia::eval_string(const std::string& code)
{
    std::lock_guard<std::mutex> lock(julia_eval_mutex);
    return jl_eval_string(code.c_str());
}

jl_value_t*
Julia::eval_file(const std::string& filename)
{
    std::ifstream is(filename);
    if (!is.is_open())
    {
        std::string alt = (filename.size() >= 3 && filename[0] == '.' && filename[1] == '.' && filename[2] == '/')
                            ? filename.substr(3)
                            : std::string("../") + filename;
        is.open(alt);
        if (!is.is_open())
        {
            std::stringstream message;
            message << "Cannot open file '" << filename << "'.";
            throw tools::runtime_error(__FILE__, __LINE__, __func__, message.str());
        }
    }
    std::stringstream ss;
    ss << is.rdbuf();
    return Julia::eval_string(ss.str());
}

void
Julia::set_alloc_check(const std::string& mode)
{
    if (mode != "off" && mode != "safe" && mode != "all")
    {
        std::stringstream message;
        message << "Unknown allocation check mode ('mode' = '" << mode << "', expected 'off', 'safe' or 'all').";
        throw tools::invalid_argument(__FILE__, __LINE__, __func__, message.str());
    }
    (void)Julia::eval_string("StreamPU.set_alloc_check(:" + mode + ")");
}

size_t
Julia::check_allocs(const std::string& function_name, std::ostream& stream)
{
    jl_function_t* check_allocs_func = jl_get_function(Julia::module, "check_allocs_text");
    int64_t status = 0;
    std::string text;
    jl_value_t* ret = nullptr;
    jl_value_t* jl_name = nullptr;
    jl_value_t* jl_status = nullptr;
    jl_value_t* jl_text = nullptr;
    JL_GC_PUSH4(&ret, &jl_name, &jl_status, &jl_text);
    jl_name = jl_pchar_to_string(function_name.data(), function_name.size());
    ret = jl_call1(check_allocs_func, jl_name);
    if (ret == nullptr || jl_exception_occurred())
    {
        jl_exception_clear();
        JL_GC_POP();
        throw tools::julia_error(__FILE__, __LINE__, __func__, "The allocation check of the Julia codelets failed.");
    }
    jl_status = jl_get_nth_field(ret, 0);
    jl_text = jl_get_nth_field(ret, 1);
    status = jl_unbox_int64(jl_status);
    text.assign(jl_string_ptr(jl_text), jl_string_len(jl_text));
    JL_GC_POP();

    if (status < 0)
    {
        std::stringstream message;
        message << "The Julia codelets cannot be checked for heap allocations: " << text;
        throw tools::julia_error(__FILE__, __LINE__, __func__, message.str());
    }
    stream << text;
    return (size_t)status;
}

Julia::GC_stats
Julia::gc_stats()
{
    int64_t out[4] = { 0, 0, 0, 0 };
    jl_function_t* gc_stats_func = jl_get_function(Julia::module, "gc_stats");
    jl_value_t* jl_out = nullptr;
    JL_GC_PUSH1(&jl_out);
    jl_out = jl_box_voidpointer((void*)out);
    (void)jl_call1(gc_stats_func, jl_out);
    JL_GC_POP();
    if (jl_exception_occurred())
    {
        jl_exception_clear();
        throw tools::julia_error(
          __FILE__, __LINE__, __func__, "The activity of the Julia garbage collector cannot be read.");
    }

    GC_stats stats;
    stats.n_collections = (uint64_t)out[0];
    stats.n_full_collections = (uint64_t)out[1];
    stats.pause_ns = (uint64_t)out[2];
    stats.allocated_bytes = (uint64_t)out[3];
    return stats;
}

jl_value_t*
Julia::box(const int64_t x)
{
    return jl_box_int64(x);
}

jl_value_t*
Julia::box(const int32_t x)
{
    return jl_box_int32(x);
}

jl_value_t*
Julia::box(const int16_t x)
{
    return jl_box_int16(x);
}

jl_value_t*
Julia::box(const int8_t x)
{
    return jl_box_int8(x);
}

jl_value_t*
Julia::box(const uint64_t x)
{
    return jl_box_uint64(x);
}

jl_value_t*
Julia::box(const uint32_t x)
{
    return jl_box_uint32(x);
}

jl_value_t*
Julia::box(const uint16_t x)
{
    return jl_box_uint16(x);
}

jl_value_t*
Julia::box(const uint8_t x)
{
    return jl_box_uint8(x);
}

jl_value_t*
Julia::box(const float x)
{
    return jl_box_float32(x);
}

jl_value_t*
Julia::box(const double x)
{
    return jl_box_float64(x);
}

jl_value_t*
Julia::box(const bool x)
{
    return jl_box_bool(x);
}

size_t
Julia::preserve(jl_value_t* v)
{
    return Ref_keeper::get()->mark(v);
}

void
Julia::release(const size_t id)
{
    Ref_keeper::get()->unmark(id);
}

jl_value_t*
Julia::call(jl_function_t* f, jl_value_t** args, const size_t n, const bool safe)
{
    if (safe)
        return Ref_keeper::get()->safe_call(f, args, n);
    else
        return Ref_keeper::get()->call(f, args, n);
}

jl_value_t*
Julia::call(std::vector<jl_value_t*>& args, const bool safe)
{
    return Julia::call((jl_function_t*)args[0], &args.data()[1], args.size() - 1, safe);
}

jl_value_t*
Julia::call(std::vector<void*>& args, const bool safe)
{
    return Julia::call((jl_function_t*)args[0], (jl_value_t**)&args.data()[1], args.size() - 1, safe);
}

}
}

#endif /* SPU_JULIA */
