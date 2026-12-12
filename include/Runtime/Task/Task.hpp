/*!
 * \file
 * \brief Class runtime::Task.
 */
#ifndef TASK_HPP_
#define TASK_HPP_

#include <chrono>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <vector>

#include "Tools/Interface/Interface_clone.hpp"
#include "Tools/Interface/Interface_reset.hpp"
#include "Tools/System/memory.hpp"

namespace spu
{
namespace module
{
class Module;
}

namespace tools
{
class Buffer_allocator;
};

namespace runtime
{
class Socket;
class Sequence;
class Pipeline;

enum status_t : int
{
    SUCCESS = 0,
    FAILURE = 1,
    FAILURE_STOP = -1,
    UNKNOWN = -2
};

enum class socket_t : uint8_t
{
    SIN,
    SOUT,
    SFWD
};

enum class datatype_t : uint8_t
{
    F64,
    F32,
    S64,
    S32,
    S16,
    S8,
    U64,
    U32,
    U16,
    U8
};

static std::unordered_map<int, std::string> status_t_to_string = { { 0, "SUCCESS" },
                                                                   { 1, "FAILURE" },
                                                                   { -1, "FAILURE_STOP" },
                                                                   { -2, "UNKNOWN" },
                                                                   { std::numeric_limits<int>::min(), "SKIPPED" } };

class Task
  : public tools::Interface_clone
  , public tools::Interface_reset
{
#ifndef DOXYGEN_SHOULD_SKIP_THIS
    friend Socket;
    friend Sequence;
    friend Pipeline;
    friend module::Module;
    friend tools::Buffer_allocator;
#endif

  protected:
    // Flat C function pointer signature for fast codelet dispatch.
    // Unlike std::function<int(Module&, Task&, const size_t)>, which passes value parameters (const size_t) by
    // rvalue reference (unsigned long&&) across its virtual call and forces frame_id onto the stack, codelet_fn_t
    // passes frame_id directly by value in a CPU register without any nullptr check or vtable indirection.
    using codelet_sig_t = int(const void*, module::Module&, Task&, size_t);
    using codelet_fn_t = codelet_sig_t*;
    // Maximum number of size_t / pointer captures supported in the inline fast codelet buffer (64 * 8 = 512 bytes).
    static constexpr size_t fast_codelet_max_captures = 64;
    static constexpr size_t fast_codelet_capacity = fast_codelet_max_captures * sizeof(size_t);

    module::Module* module;
    const std::string name;
    bool stats;
    bool fast;
    bool debug;
    bool outbuffers_allocated;
    bool debug_hex;
    bool replicable;
    // Cached hot-path flags updated whenever fast, stats, debug, n_frames, or n_frames_per_wave change:
    // - is_single_wave_exec: true when n_frames == n_frames_per_wave (n_waves == 1)
    // - is_fast_exec:        true when fast && !stats && !debug && is_single_wave_exec
    bool is_single_wave_exec;
    bool is_fast_exec;
    int32_t debug_limit;
    uint8_t debug_precision;
    int32_t debug_frame_max;
    std::function<int(module::Module& m, Task& t, const size_t frame_id)> codelet;
    // Direct function pointer for trivially copyable codelet lambdas (stored in fast_codelet_data).
    // Falls back to &Task::call_std_function_codelet when a pre-constructed std::function or a large/non-trivially
    // copyable functor is registered.
    codelet_fn_t fast_codelet_fn;
    // Direct pointer to the trailing "status" output socket (this->sockets.back().get()) and the address of its
    // internal `void* dataptr` field (&this->status_socket->dataptr). Storing `status_dataptr_ptr` allows `Task::exec`
    // to be inlined in `Task.hxx` (where `Socket` is still an incomplete forward-declared type) and avoids both
    // `sockets.back()` vector arithmetic and struct offset addition on every task execution.
    Socket* status_socket;
    void** status_dataptr_ptr;
    size_t n_input_sockets;
    size_t n_output_sockets;
    size_t n_fwd_sockets;

    std::vector<int> status;

    // stats
    uint32_t n_calls;
    std::chrono::nanoseconds duration_total;
    std::chrono::nanoseconds duration_min;
    std::chrono::nanoseconds duration_max;

    std::vector<std::string> timers_name;
    std::vector<uint32_t> timers_n_calls;
    std::vector<std::chrono::nanoseconds> timers_total;
    std::vector<std::chrono::nanoseconds> timers_min;
    std::vector<std::chrono::nanoseconds> timers_max;

    Socket* last_input_socket;

    // precomputed values to speedup the task execution
    std::vector<int8_t*> sockets_dataptr_init;
    std::vector<size_t> sockets_databytes_per_frame;
    std::vector<std::vector<int8_t>> sockets_data;

    // Inline storage for trivially copyable codelet lambdas (placed after the hot scalar/vector fields of Task so
    // the unused tail of the buffer never separates hot fields across L1 cache lines).
    alignas(double) uint8_t fast_codelet_data[fast_codelet_capacity];

    // Description of the task, for the documentation only (cold: after the hot fields).
    std::string doc;

  public:
    std::vector<std::shared_ptr<Socket>> fake_input_sockets;
    std::vector<std::shared_ptr<Socket>> sockets;

    Task(module::Module& module,
         const std::string& name,
         const bool stats = false,
         const bool fast = false,
         const bool debug = false,
         const bool outbuffers_allocated = false);

    virtual ~Task() = default;

    void reset();

    void set_stats(const bool stats);
    void set_fast(const bool fast);
    void set_debug(const bool debug);
    void set_debug_hex(const bool debug_hex);
    void set_debug_limit(const uint32_t limit);
    void set_debug_precision(const uint8_t prec);
    void set_debug_frame_max(const uint32_t limit);
    void set_replicability(const bool replicable);
    void set_outbuffers_allocated(const bool outbuffers_allocated);

    inline bool is_stats() const;
    inline bool is_fast() const;
    inline bool is_debug() const;
    inline bool is_debug_hex() const;
    inline bool is_last_input_socket(const Socket& s_in) const;
    inline bool is_outbuffers_allocated() const;
    bool is_stateless() const;
    bool is_stateful() const;
    bool is_replicable() const;
    bool can_exec() const;

    inline module::Module& get_module() const;
    inline std::string get_name() const;
    inline uint32_t get_n_calls() const;
    //! Description of the task (empty when not given), for the documentation.
    inline const std::string& get_doc() const;
    //! Sets the description of the task: what it does, in one or a few sentences.
    void set_doc(const std::string& doc);

    // get stats
    std::chrono::nanoseconds get_duration_total() const;
    std::chrono::nanoseconds get_duration_avg() const;
    std::chrono::nanoseconds get_duration_min() const;
    std::chrono::nanoseconds get_duration_max() const;
    const std::vector<std::string>& get_timers_name() const;
    const std::vector<uint32_t>& get_timers_n_calls() const;
    const std::vector<std::chrono::nanoseconds>& get_timers_total() const;
    const std::vector<std::chrono::nanoseconds>& get_timers_min() const;
    const std::vector<std::chrono::nanoseconds>& get_timers_max() const;

    size_t get_n_input_sockets() const;
    size_t get_n_output_sockets() const;
    size_t get_n_fwd_sockets() const;
    size_t get_n_static_input_sockets() const;

    inline const std::vector<int>& exec(const int frame_id = -1, const bool managed_memory = true);

    inline Socket& operator[](const size_t id);
    Socket& operator[](const std::string& sck_name);

    inline void update_timer(const size_t id, const std::chrono::nanoseconds& duration);

    Task* clone() const;

    inline const std::vector<int>& get_status() const;

    void bind(Socket& s_out, const int priority = -1); // deprecated
    void operator=(Socket& s_out);
    size_t unbind(Socket& s_out);

    void bind(Task& t_out, const int priority = -1); // deprecated
    void operator=(Task& t_out);
    size_t unbind(Task& t_out);

  protected:
    void _bind(Socket& s_out, const int priority = -1);
    void _bind(Task& t_out, const int priority = -1);

    void _exec(const int frame_id = -1, const bool managed_memory = true);

    void register_timer(const std::string& key);

    template<typename T>
    size_t create_2d_socket_in(const std::string& name, const size_t n_rows, const size_t n_cols);
    size_t create_2d_socket_in(const std::string& name,
                               const size_t n_rows,
                               const size_t n_cols,
                               const std::type_index& datatype);
    size_t create_2d_socket_in(const std::string& name,
                               const size_t n_rows,
                               const size_t n_cols,
                               const datatype_t datatype);

    template<typename T>
    size_t create_2d_socket_out(const std::string& name,
                                const size_t n_rows,
                                const size_t n_cols,
                                const bool hack_status = false);
    size_t create_2d_socket_out(const std::string& name,
                                const size_t n_rows,
                                const size_t n_cols,
                                const std::type_index& datatype,
                                const bool hack_status = false);
    size_t create_2d_socket_out(const std::string& name,
                                const size_t n_rows,
                                const size_t n_cols,
                                const datatype_t datatype,
                                const bool hack_status = false);

    template<typename T>
    size_t create_2d_socket_fwd(const std::string& name, const size_t n_rows, const size_t n_cols);
    size_t create_2d_socket_fwd(const std::string& name,
                                const size_t n_rows,
                                const size_t n_cols,
                                const std::type_index& datatype);
    size_t create_2d_socket_fwd(const std::string& name,
                                const size_t n_rows,
                                const size_t n_cols,
                                const datatype_t datatype);

    void create_codelet(std::function<int(module::Module& m, Task& t, const size_t frame_id)>& codelet);

    template<typename F,
             typename std::enable_if<!std::is_same<typename std::decay<F>::type,
                                                   std::function<int(module::Module&, Task&, const size_t)>>::value,
                                     int>::type = 0>
    inline void create_codelet(F&& codelet);

    void update_n_frames(const size_t old_n_frames, const size_t new_n_frames);

    void update_n_frames_per_wave(const size_t old_n_frames_per_wave, const size_t new_n_frames_per_wave);

    // Function to allocate task's out sockets
    void allocate_outbuffers();
    // Function to deallocate all tasks out buffers
    void deallocate_outbuffers();

  private:
    template<typename DF>
    static int call_fast_codelet(const void* data, module::Module& m, Task& t, size_t frame_id);
    static int call_std_function_codelet(const void* data, module::Module& m, Task& t, size_t frame_id);
    template<typename DF>
    inline void register_fast_codelet(const DF& codelet, std::true_type);
    template<typename DF>
    inline void register_fast_codelet(const DF& codelet, std::false_type);
    inline void update_fast_exec_flags();
    const std::vector<int>& _exec_general(const int frame_id, const bool managed_memory);
    void _exec_slow(const int frame_id, const bool managed_memory);
    size_t _exec_debug_before();
    void _exec_debug_after(const size_t max_n_chars);
    [[noreturn]] void throw_invalid_frame_id(const int frame_id) const;
    [[noreturn]] void throw_cannot_exec() const;

    template<typename T>
    inline Socket& create_2d_socket(const std::string& name,
                                    const size_t n_rows,
                                    const size_t n_cols,
                                    const socket_t type,
                                    const bool hack_status = false);
};
}
}

#ifndef DOXYGEN_SHOULD_SKIP_THIS
#include "Runtime/Task/Task.hxx"
#endif

#endif /* TASK_HPP_ */
