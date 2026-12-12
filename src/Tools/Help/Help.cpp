#include <algorithm>
#include <vector>

#include "Tools/Help/Help.hpp"

using namespace spu;
using namespace spu::tools;

namespace
{
// Name shown for a module: its custom name when it has one, its class name otherwise.
std::string
display_name(const module::Module& mdl)
{
    return mdl.get_custom_name().empty() ? mdl.get_name() : mdl.get_custom_name();
}

// Writes `text` (a description, maybe of several lines) with `indent` spaces before each line.
void
write_doc(std::ostream& out, const std::string& text, const size_t indent)
{
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
        if (line.empty())
            out << "\n";
        else
            out << std::string(indent, ' ') << line << "\n";
}

const char*
direction(const runtime::Socket& sck)
{
    switch (sck.get_type())
    {
        case runtime::socket_t::SIN:
            return "in";
        case runtime::socket_t::SOUT:
            return "out";
        case runtime::socket_t::SFWD:
            return "fwd";
    }
    return "?";
}

// `float32[1024]`: the type and the number of elements of one frame.
std::string
shape(const runtime::Socket& sck)
{
    const size_t n_frames = std::max<size_t>(1, sck.get_task().get_module().get_n_frames());
    return sck.get_datatype_string() + "[" + std::to_string(sck.get_n_elmts() / n_frames) + "]";
}

// The `status` output socket is in every task: shown only in the verbose help.
bool
shown(const runtime::Socket& sck, const bool verbose)
{
    return verbose || !(sck.get_type() == runtime::socket_t::SOUT && sck.get_name() == "status");
}

std::string
details(const runtime::Socket& sck)
{
    std::stringstream out;
    out << "databytes = " << std::dec << sck.get_databytes() << ", dataptr = " << sck.get_dataptr()
        << ", address = " << static_cast<const void*>(&sck);
    return out.str();
}

std::string
pad(const std::string& text, const size_t width)
{
    return text.size() >= width ? text : text + std::string(width - text.size(), ' ');
}

// A line of titles, then one line per socket, in columns: direction, name, type[size], description. The next lines
// of a description of several lines are aligned under its first line.
void
write_sockets(std::ostream& out, const runtime::Task& tsk, const bool verbose, const size_t indent)
{
    std::vector<const runtime::Socket*> sockets;
    for (auto& s : tsk.sockets)
        if (shown(*s, verbose)) sockets.push_back(s.get());
    if (sockets.empty()) return;
    const std::string t_dir = "direction", t_name = "socket", t_shape = "type", t_doc = "description";
    size_t w_name = t_name.size(), w_shape = t_shape.size();
    bool any_doc = verbose;
    for (auto s : sockets)
    {
        w_name = std::max(w_name, s->get_name().size());
        w_shape = std::max(w_shape, shape(*s).size());
        any_doc = any_doc || !s->get_doc().empty();
    }
    const size_t w_dir = t_dir.size() + 2;
    const size_t column = indent + w_dir + w_name + 2 + w_shape + 2;
    std::string titles = std::string(indent, ' ') + pad(t_dir, w_dir) + pad(t_name, w_name + 2) +
                         (any_doc ? pad(t_shape, w_shape + 2) + t_doc : t_shape);
    out << titles << "\n";
    for (auto s : sockets)
    {
        std::string doc = s->get_doc();
        if (verbose) doc += (doc.empty() ? "(" : "\n(") + details(*s) + ")";
        std::string line = std::string(indent, ' ') + pad(direction(*s), w_dir) + pad(s->get_name(), w_name + 2) +
                           pad(shape(*s), w_shape + 2);
        std::istringstream doc_lines(doc);
        std::string doc_line;
        bool first = true;
        while (std::getline(doc_lines, doc_line))
        {
            if (first)
                line += doc_line;
            else
                line += "\n" + std::string(column, ' ') + doc_line;
            first = false;
        }
        line.erase(line.find_last_not_of(' ') + 1); // no trailing spaces when there is no description
        out << line << "\n";
    }
}

void
write_task(std::ostream& out, const runtime::Task& tsk, const bool verbose, const size_t indent)
{
    out << tsk.get_name() << "  (" << (tsk.is_replicable() ? "replicable" : "not replicable");
    if (verbose) out << ", address = " << static_cast<const void*>(&tsk);
    out << ")\n";
    write_doc(out, tsk.get_doc(), indent + 2);
    write_sockets(out, tsk, verbose, indent + 2);
}
}

void
spu::tools::help(const spu::module::Module& mdl, const bool& verbose, std::ostream& stream)
{
    stream << get_help(mdl, verbose) << std::endl;
}

void
spu::tools::help(const spu::runtime::Task& tsk, const bool& verbose, std::ostream& stream)
{
    stream << get_help(tsk, verbose) << std::endl;
}

void
spu::tools::help(const spu::runtime::Socket& sck, const bool& verbose, std::ostream& stream)
{
    stream << get_help(sck, verbose) << std::endl;
}

// Module Adder  (Binaryop<add>, n_frames = 1)
//   Adds two signals, element by element.
//
//   perform  (replicable)
//     in   in0  float32[1024]  first operand
//     in   in1  float32[1024]  second operand
//     out  out  float32[1024]  sum
std::string
spu::tools::get_help(const spu::module::Module& mdl, const bool& verbose)
{
    std::stringstream message;
    message << "Module " << display_name(mdl) << "  (";
    if (!mdl.get_custom_name().empty()) message << mdl.get_name() << ", ";
    message << "n_frames = " << mdl.get_n_frames();
    if (verbose)
        message << ", short name = " << mdl.get_short_name() << ", address = " << static_cast<const void*>(&mdl);
    message << ")\n";
    write_doc(message, mdl.get_doc(), 2);
    for (auto& t : mdl.tasks)
    {
        message << "\n  ";
        write_task(message, *t, verbose, 2);
    }
    return message.str();
}

// Task Adder.perform  (replicable)
//   in   in0  float32[1024]  first operand
//   ...
std::string
spu::tools::get_help(const spu::runtime::Task& tsk, const bool& verbose)
{
    std::stringstream message;
    message << "Task " << display_name(tsk.get_module()) << ".";
    write_task(message, tsk, verbose, 0);
    return message.str();
}

// Socket Adder.perform::in0  (in, float32[1024])
//   first operand
std::string
spu::tools::get_help(const spu::runtime::Socket& sck, const bool& verbose)
{
    std::stringstream message;
    message << "Socket " << display_name(sck.get_task().get_module()) << "." << sck.get_task().get_name()
            << "::" << sck.get_name() << "  (" << direction(sck) << ", " << shape(sck);
    if (verbose) message << ", " << details(sck);
    message << ")\n";
    write_doc(message, sck.get_doc(), 2);
    return message.str();
}
