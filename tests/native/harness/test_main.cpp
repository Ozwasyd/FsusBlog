import std;
import fsus.test;

int main(int argc, char** argv) {
    try {
        return fsus::test::run_cli(argc, argv, "FsusBlogV3 Native C++23 Test Suite");
    } catch (const std::exception& ex) {
        std::cerr << "[TEST HARNESS ERROR] " << ex.what() << "\n";
        return 2;
    }
}
