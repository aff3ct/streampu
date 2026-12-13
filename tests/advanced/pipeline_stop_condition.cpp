// Stop a pipeline with a stop condition when its last stage has several threads.
//
// The source stage sends the frames to the threads of the last stage in turn. When one of these threads stops, the
// source blocks on its full channel and the other threads would wait forever for their next frame: the stage has to
// cancel its waiting. The pipeline is run and stopped many times; a watchdog fails the test if one run does not end.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <getopt.h>
#include <iostream>
#include <mutex>
#include <thread>

#include <streampu.hpp>
using namespace spu;

int
main(int argc, char** argv)
{
    size_t n_threads = 2;   // threads of the last stage
    size_t n_runs = 200;    // runs of the pipeline
    size_t n_frames = 50;   // calls to the stop condition before it returns true
    size_t buffer_size = 4; // size of the channels between the stages
    bool active_waiting = false;
    size_t sleep_ns = 0; // time spent by the last stage on a frame
    int timeout_s = 20;  // per run

    option longopts[] = { { "n-threads", required_argument, NULL, 't' },
                          { "n-runs", required_argument, NULL, 'r' },
                          { "n-frames", required_argument, NULL, 'n' },
                          { "buffer-size", required_argument, NULL, 'u' },
                          { "active-waiting", no_argument, NULL, 'w' },
                          { "sleep-ns", required_argument, NULL, 's' },
                          { "help", no_argument, NULL, 'h' },
                          { 0 } };
    while (true)
    {
        const int opt = getopt_long(argc, argv, "t:r:n:u:s:wh", longopts, 0);
        if (opt == -1) break;
        switch (opt)
        {
            case 't':
                n_threads = atoi(optarg);
                break;
            case 'r':
                n_runs = atoi(optarg);
                break;
            case 'n':
                n_frames = atoi(optarg);
                break;
            case 'u':
                buffer_size = atoi(optarg);
                break;
            case 'w':
                active_waiting = true;
                break;
            case 's':
                sleep_ns = atoi(optarg);
                break;
            case 'h':
                std::cout << "usage: " << argv[0]
                          << " [-t n_threads] [-r n_runs] [-n n_frames] [-u buffer_size] [-s sleep_ns] [-w]"
                          << std::endl;
                exit(0);
            default:
                exit(1);
        }
    }

    std::cout << "#   - n_threads      = " << n_threads << std::endl;
    std::cout << "#   - n_runs         = " << n_runs << std::endl;
    std::cout << "#   - n_frames       = " << n_frames << std::endl;
    std::cout << "#   - buffer_size    = " << buffer_size << std::endl;
    std::cout << "#   - sleep_ns       = " << sleep_ns << std::endl;
    std::cout << "#   - active_waiting = " << (active_waiting ? "yes" : "no") << std::endl;

    // watchdog: a run that does not end within `timeout_s` seconds is a deadlock
    std::mutex mtx;
    std::condition_variable cnd;
    size_t n_done = 0;
    bool finished = false;
    std::thread watchdog(
      [&]()
      {
          std::unique_lock<std::mutex> lock(mtx);
          size_t last = n_done;
          while (!finished)
          {
              if (!cnd.wait_for(lock, std::chrono::seconds(timeout_s), [&]() { return finished || n_done != last; }))
              {
                  std::cerr << "# Run " << n_done << " did not end after " << timeout_s << " s: deadlock." << std::endl;
                  std::_Exit(EXIT_FAILURE);
              }
              last = n_done;
          }
      });

    const int data_length = 64;
    for (size_t r = 0; r < n_runs; r++)
    {
        // a new pipeline at each run: its threads start with the run
        module::Source_random<uint8_t> source(data_length);
        module::Relayer<uint8_t> relayer(data_length);
        relayer.set_ns(sleep_ns);
        module::Sink_NO<uint8_t> sink(data_length);
        relayer["relay::in"] = source["generate::out_data"];
        sink["send::in_data"] = relayer["relay::out"];

        runtime::Pipeline pipeline(source("generate"),
                                   {
                                     { { &source("generate") }, { &source("generate") } },
                                     { { &relayer("relay") }, {} },
                                   },
                                   { 1, n_threads },
                                   { buffer_size },
                                   { active_waiting });

        // the first thread of the last stage (the one that calls `exec`) is slower than the others: its channel
        // fills up while the channels of the others empty, as when the condition waits for a lock (the GIL of Python)
        const auto main_id = std::this_thread::get_id();
        std::atomic<size_t> n_calls(0);
        pipeline.exec(
          [&]()
          {
              if (std::this_thread::get_id() == main_id) std::this_thread::sleep_for(std::chrono::microseconds(50));
              return ++n_calls >= n_frames;
          });
        std::lock_guard<std::mutex> lock(mtx);
        n_done++;
        cnd.notify_one();
    }

    {
        std::lock_guard<std::mutex> lock(mtx);
        finished = true;
        cnd.notify_one();
    }
    watchdog.join();
    std::cout << "# " << n_runs << " runs, all stopped." << std::endl;
    return EXIT_SUCCESS;
}
