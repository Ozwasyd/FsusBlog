import std;
import fsus.secure_mem;
import fsus.pqc;
import fsus.cli;

int main(int argc, char** argv) {
    fsus::sec::harden_process_memory();
    try {
        (void)fsus::pqc::run_power_on_self_tests(false);
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << "\n";
        return 1;
    }
    std::vector<std::string_view> args;
    if (argc > 1) {
        args.reserve(static_cast<std::size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
    }
    return fsus::cli::run_cli(args);
}
