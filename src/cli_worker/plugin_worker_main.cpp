import std;
import fsus.secure_mem;
import fsus.js;

int main() {
    fsus::sec::harden_process_memory();
    constexpr std::size_t kMaxRequestBytes = fsus::js::MaxMarkdownBytes * 2 + fsus::js::MaxSourceBytes * 2 + 4096;
    std::vector<std::uint8_t> stdin_bytes;
    stdin_bytes.reserve(4096);

    char buf[4096];
    while (std::cin.read(buf, sizeof(buf)) || std::cin.gcount() > 0) {
        auto n = static_cast<std::size_t>(std::cin.gcount());
        if (stdin_bytes.size() + n > kMaxRequestBytes) {
            return 1;
        }
        stdin_bytes.insert(stdin_bytes.end(),
                           reinterpret_cast<const std::uint8_t*>(buf),
                           reinterpret_cast<const std::uint8_t*>(buf) + n);
        if (std::cin.eof()) break;
    }

    std::vector<std::uint8_t> out_md;
    int rc = fsus::js::execute_pure_plugin_stdio(stdin_bytes, out_md);
    if (rc == 0 && !out_md.empty()) {
        std::cout.write(reinterpret_cast<const char*>(out_md.data()),
                        static_cast<std::streamsize>(out_md.size()));
        std::cout.flush();
    }
    return rc;
}
