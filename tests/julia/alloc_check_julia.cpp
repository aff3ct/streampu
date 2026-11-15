#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#include <streampu.hpp>
using namespace spu;
using namespace spu::runtime;

// In-place codelet: it never allocates.
static const char* code_clean = R""""(
    function spu_test_clean(sck_in, sck_out, rnt_frame_id, rnt_n_frames_per_wave)
        for n in eachindex(sck_in)
            sck_out[n] = sck_in[n] + one(eltype(sck_in))
        end
        return 0
    end
)"""";

// Same computation through a temporary array: one heap allocation per execution.
static const char* code_alloc = R""""(
    function spu_test_alloc(sck_in, sck_out, rnt_frame_id, rnt_n_frames_per_wave)
        tmp = sck_in .+ one(eltype(sck_in))
        copyto!(sck_out, tmp)
        return 0
    end
)"""";

// Closure (the type of the function has no singleton instance): it captures the increment and never allocates.
static const char* code_closure = R""""(
    const spu_test_closure = let inc = UInt8(1)
        (sck_in, sck_out, rnt_frame_id, rnt_n_frames_per_wave) -> begin
            for n in eachindex(sck_in)
                sck_out[n] = sck_in[n] + inc
            end
            return 0
        end
    end
)"""";

struct Result
{
    std::string log;           // what StreamPU printed on `std::clog` when it compiled the codelet
    tools::Julia::GC_stats gc; // activity of the collector over the executions that follow
    bool data_ok;              // the codelet incremented the data
};

// Builds `initializer -> codelet -> finalizer`, compiles the codelet (first execution) then executes it `n_exec` times.
static Result
run_chain(module::Stateless_Julia& mod, const size_t data_length, const size_t n_exec, const size_t n_threads = 1)
{
    module::Initializer<uint8_t> initializer(data_length);
    module::Finalizer<uint8_t> finalizer(data_length);

    mod["process::in"] = initializer["initialize::out"];
    finalizer["finalize::in"] = mod["process::out"];

    Result res;
    {
        runtime::Sequence sequence(initializer("initialize"), n_threads);

        std::stringstream log;
        std::streambuf* clog_buf = std::clog.rdbuf(log.rdbuf());
        sequence.exec([]() { return true; });
        std::clog.rdbuf(clog_buf);
        res.log = log.str();

        size_t counter = 0;
        const tools::Julia::GC_stats before = tools::Julia::gc_stats();
        sequence.exec([&counter, n_exec]() { return ++counter >= n_exec; });
        const tools::Julia::GC_stats after = tools::Julia::gc_stats();
        res.gc.n_collections = after.n_collections - before.n_collections;
        res.gc.n_full_collections = after.n_full_collections - before.n_full_collections;
        res.gc.pause_ns = after.pause_ns - before.pause_ns;
        res.gc.allocated_bytes = after.allocated_bytes - before.allocated_bytes;

        res.data_ok = true;
        for (auto cur_finalizer : sequence.get_cloned_modules<module::Finalizer<uint8_t>>(finalizer))
            for (const auto v : cur_finalizer->get_final_data()[0])
                res.data_ok &= (v == 1);
    }

    mod["process::in"].unbind(initializer["initialize::out"]);
    finalizer["finalize::in"].unbind(mod["process::out"]);
    return res;
}

static void
create_task(module::Stateless_Julia& mod, const size_t data_length)
{
    runtime::Task& t = mod.create_task("process");
    mod.create_socket_in<uint8_t>(t, "in", data_length);
    mod.create_socket_out<uint8_t>(t, "out", data_length);
}

static bool
check(const bool condition, const std::string& what)
{
    std::cout << "# " << (condition ? "[ok]  " : "[KO]  ") << what << std::endl;
    return condition;
}

int
main()
{
    tools::Julia::init();
    tools::Julia::set_alloc_check("safe"); // the default mode, whatever 'SPU_JL_ALLOC_CHECK'

    const size_t data_length = 1024;
    const size_t n_exec = 20000;
    bool passed = true;

    // unsafe module: not checked when it is compiled
    module::Stateless_Julia mod_clean(false);
    create_task(mod_clean, data_length);
    mod_clean.create_codelet(mod_clean("process"), code_clean, "spu_test_clean");
    const Result res_clean = run_chain(mod_clean, data_length, n_exec);

    // safe module: checked when it is compiled
    module::Stateless_Julia mod_alloc(true);
    create_task(mod_alloc, data_length);
    mod_alloc.create_codelet(mod_alloc("process"), code_alloc, "spu_test_alloc");
    const Result res_alloc = run_chain(mod_alloc, data_length, n_exec);

    // safe module, the codelet is a Julia object (a closure) given to the module, not a function found by its name
    (void)tools::Julia::eval_string(code_closure);
    module::Stateless_Julia mod_closure(true);
    create_task(mod_closure, data_length);
    mod_closure.create_codelet_function(mod_closure("process"), tools::Julia::eval_string("spu_test_closure"));
    const Result res_closure = run_chain(mod_closure, data_length, n_exec, 2); // 2 threads: the module is cloned

    std::cout << "# clean codelet:      " << res_clean.gc.n_collections << " collection(s), "
              << res_clean.gc.allocated_bytes << " byte(s) allocated over " << n_exec << " executions" << std::endl;
    std::cout << "# allocating codelet: " << res_alloc.gc.n_collections << " collection(s), "
              << res_alloc.gc.allocated_bytes << " byte(s) allocated over " << n_exec << " executions" << std::endl;
    std::cout << "# closure codelet:    " << res_closure.gc.n_collections << " collection(s), "
              << res_closure.gc.allocated_bytes << " byte(s) allocated over " << n_exec << " executions" << std::endl;

    passed &= check(res_clean.data_ok && res_alloc.data_ok && res_closure.data_ok, "the codelets increment the data");

    // dynamic counter: reading the counters allocates a few bytes, an allocating codelet at least the data it copies
    passed &= check(res_clean.gc.n_collections == 0 && res_clean.gc.allocated_bytes < 4096,
                    "clean codelet: no collection, no allocation");
    passed &= check(res_closure.gc.n_collections == 0 && res_closure.gc.allocated_bytes < 4096,
                    "closure codelet: no collection, no allocation");
    passed &= check(res_alloc.gc.allocated_bytes >= n_exec * data_length,
                    "allocating codelet: at least one temporary array per execution");

    // static check
    passed &= check(res_clean.log.empty(), "unsafe module: nothing is printed when its codelet is compiled");

    std::stringstream report;
    bool available = true;
    size_t n_may_allocate = 0;
    try
    {
        n_may_allocate = tools::Julia::check_allocs("", report);
    }
    catch (const tools::julia_error&)
    {
        available = false;
    }

    if (available)
    {
        std::cout << "#" << std::endl << report.str() << "#" << std::endl;
        passed &= check(res_alloc.log.find("'spu_test_alloc' may allocate") != std::string::npos,
                        "safe module: a warning is printed when its allocating codelet is compiled");
        passed &= check(res_closure.log.empty(), "safe module: nothing is printed for the allocation-free closure");
        passed &= check(n_may_allocate == 1, "explicit check: one codelet out of three may allocate");
        passed &= check(report.str().find("'spu_test_clean' is allocation-free") != std::string::npos,
                        "explicit check: the codelet of the unsafe module is proven allocation-free");

        // check of one function
        std::stringstream report_one;
        passed &= check(tools::Julia::check_allocs("spu_test_alloc", report_one) == 1 &&
                          report_one.str().find("spu_test_clean") == std::string::npos,
                        "explicit check of one function: only this function is reported");
        passed &= check(tools::Julia::check_allocs("spu_test_clean", report_one) == 0,
                        "explicit check of one function: the allocation-free function is not counted");
        bool unknown_throws = false;
        try
        {
            tools::Julia::check_allocs("spu_test_unknown", report_one);
        }
        catch (const tools::julia_error&)
        {
            unknown_throws = true;
        }
        passed &= check(unknown_throws, "explicit check of one function: an unknown function is an error");
    }
    else
    {
        std::cout << "# AllocCheck.jl is not installed: the static check is skipped." << std::endl;
        passed &= check(res_alloc.log.find("AllocCheck.jl package is not installed") != std::string::npos,
                        "safe module: the missing package is reported once");
        passed &= check(res_closure.log.empty(), "safe module: the missing package is not reported twice");
    }

    if (passed)
        std::cout << "# " << rang::style::bold << rang::fg::green << "Tests passed!" << rang::style::reset << std::endl;
    else
        std::cout << "# " << rang::style::bold << rang::fg::red << "Tests failed :-(" << rang::style::reset
                  << std::endl;

    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
