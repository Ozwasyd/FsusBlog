#include <ctime>
import std;
import fsus.zip;
using namespace std::chrono;
using fsus::zip::ZipEntry;
int main(int argc, char** argv) {
    if (argc != 5) return 2;
    const std::string mode = argv[1]; const std::size_t n = std::stoul(argv[2]), len = std::stoul(argv[3]); const double seconds = std::stod(argv[4]);
    std::vector<ZipEntry> entries; std::mt19937 rng(123456);
    const std::string pattern = "# Article\n\nAn isolated Markdown fixture with numbers and repeated words. Chinese text.\n";
    for (std::size_t i=0; i<n; ++i) {
        ZipEntry e; e.path="articles/"+std::to_string(i)+".md"; e.data.resize(len);
        for (std::size_t j=0;j<len;++j) e.data[j]=mode=="random"? static_cast<unsigned char>(rng()):static_cast<unsigned char>(pattern[(i+j)%pattern.size()]);
        if (mode=="stored") e.store_uncompressed=true;
        entries.push_back(std::move(e));
    }
    auto first=fsus::zip::build_zip_archive(entries,1); const auto crc=fsus::zip::crc32(first);
    auto decoded=fsus::zip::read_zip_archive(first,n+1,128u*1024*1024); if(!decoded||decoded->size()!=n)return 3;
    for(std::size_t i=0;i<n;++i)if((*decoded)[i].path!=entries[i].path||(*decoded)[i].data!=entries[i].data)return 4;
    std::vector<double> elapsed; elapsed.reserve(1000000); std::uint64_t accum=0; for(int i=0;i<20;++i) accum+=fsus::zip::build_zip_archive(entries,1).size();
    auto start=steady_clock::now(); auto cpu0=std::clock(); auto deadline=start+duration<double>(seconds);
    do { auto t0=steady_clock::now(); auto v=fsus::zip::build_zip_archive(entries,1); auto t1=steady_clock::now(); if(v.size()!=first.size())return 5; accum+=v.size(); elapsed.push_back(duration<double,std::micro>(t1-t0).count()); } while(steady_clock::now()<deadline);
    double cpu=double(std::clock()-cpu0)/CLOCKS_PER_SEC; std::sort(elapsed.begin(),elapsed.end());
    auto p=[&](double q){return elapsed[std::min(elapsed.size()-1,std::size_t(std::ceil(elapsed.size()*q)-1))];};
    std::cout<<"{\"mode\":\""<<mode<<"\",\"entries\":"<<n<<",\"bytes_per_entry\":"<<len<<",\"archive_bytes\":"<<first.size()<<",\"crc32\":"<<crc<<",\"ops\":"<<elapsed.size()<<",\"cpu_us_per_op\":"<<cpu*1e6/elapsed.size()<<",\"p50_us\":"<<p(.50)<<",\"p95_us\":"<<p(.95)<<",\"p99_us\":"<<p(.99)<<",\"p999_us\":"<<p(.999)<<",\"accum\":"<<accum<<"}\n";
}
