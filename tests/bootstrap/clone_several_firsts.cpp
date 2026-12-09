#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <streampu.hpp>
using namespace spu;
using namespace spu::runtime;

// A sequence with two first tasks and a task fed by both of them:
//
//   ini1 -> inc -> add -> fin
//   ini2 --------> add
//
// Checks its first and last tasks, then clones it: 'Sequence::clone' rebuilds the sequence from these two lists.

static bool
check_tasks(const std::string& what,
            const std::vector<std::vector<runtime::Task*>>& tasks,
            const std::vector<std::string>& expected)
{
    std::vector<std::string> names;
    for (auto t : tasks[0])
        names.push_back(t->get_module().get_custom_name() + "::" + t->get_name());

    std::cout << "# " << what << ":";
    for (auto& n : names)
        std::cout << " " << n;
    std::cout << std::endl;

    return names == expected;
}

int
main(int argc, char** argv)
{
    size_t n_threads = 1;
    for (int a = 1; a + 1 < argc; a++)
        if (std::string(argv[a]) == "-t") n_threads = std::atoi(argv[a + 1]);

    std::cout << "##############################" << std::endl;
    std::cout << "# Test: Clone several firsts #" << std::endl;
    std::cout << "##############################" << std::endl;
    std::cout << "#" << std::endl;
    std::cout << "# Command line arguments:" << std::endl;
    std::cout << "#   - n_threads = " << n_threads << std::endl;
    std::cout << "#" << std::endl;

    const size_t data_length = 16;
    module::Initializer<uint8_t> ini1(data_length), ini2(data_length);
    module::Incrementer<uint8_t> inc(data_length);
    module::Binaryop_add<uint8_t> add(data_length);
    module::Finalizer<uint8_t> fin(data_length);
    ini1.set_custom_name("ini1");
    ini2.set_custom_name("ini2");
    inc.set_custom_name("inc");
    add.set_custom_name("add");
    fin.set_custom_name("fin");
    ini1.set_init_data(std::vector<uint8_t>(data_length, 1));
    ini2.set_init_data(std::vector<uint8_t>(data_length, 10));

    inc["increment::in"] = ini1["initialize::out"];
    add["perform::in0"] = inc["increment::out"];
    add["perform::in1"] = ini2["initialize::out"];
    fin["finalize::in"] = add["perform::out"];

    const std::vector<std::string> expected_firsts = { "ini1::initialize", "ini2::initialize" };
    const std::vector<std::string> expected_lasts = { "fin::finalize" };
    const uint8_t expected_data = 1 + 1 + 10;

    std::vector<runtime::Task*> firsts = { &ini1("initialize"), &ini2("initialize") };
    runtime::Sequence sequence(firsts, n_threads);

    unsigned int test_results = 0;
    if (!check_tasks("firsts", sequence.get_firsts_tasks(), expected_firsts)) test_results++;
    if (!check_tasks("lasts", sequence.get_lasts_tasks(), expected_lasts)) test_results++;

    sequence.exec_seq();
    for (auto d : fin.get_final_data()[0])
        if (d != expected_data) test_results++;

    std::unique_ptr<runtime::Sequence> clone(sequence.clone());
    if (!check_tasks("firsts (clone)", clone->get_firsts_tasks(), expected_firsts)) test_results++;
    if (!check_tasks("lasts (clone)", clone->get_lasts_tasks(), expected_lasts)) test_results++;

    clone->exec_seq();
    auto clone_finalizers = clone->get_modules<module::Finalizer<uint8_t>>();
    if (clone_finalizers.size() != n_threads) test_results++;
    for (auto d : clone_finalizers[0]->get_final_data()[0])
        if (d != expected_data) test_results++;

    if (test_results == 0)
        std::cout << "# " << rang::style::bold << rang::fg::green << "Tests passed!" << rang::style::reset << std::endl;
    else
        std::cout << "# " << rang::style::bold << rang::fg::red << "Tests failed :-(" << rang::style::reset
                  << std::endl;

    return test_results;
}
