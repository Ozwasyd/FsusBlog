import sys,pathlib
src=pathlib.Path('src/http_public/http2_hpack.cpp').read_text()
table=src[src.index('constexpr std::array<HuffmanCode, 257> HuffmanCodes'):src.index('constexpr std::uint32_t Emit')]
writers=src[src.index('struct HuffmanWriter'):src.index('constexpr std::size_t huffman_size')]
probe=pathlib.Path(sys.argv[1]).read_text()
literal=probe[probe.index('int literal_main'):probe.index('#undef encode')]
literal=literal.replace('std::string decoded;\n      if(fsus::http2::hpack::huffman_decode({ptr,len},decoded,n)!=fsus::http2::hpack::DecodeStatus::Ok||decoded!=s)return 4;','')
literal=literal.replace('std::string decoded; if(fsus::http2::hpack::huffman_decode({out.data()+8,len},decoded,n)!=fsus::http2::hpack::DecodeStatus::Ok||decoded!=s)return 4; ','')
assert 'fsus::' not in literal
headers='#include <algorithm>\n#include <array>\n#include <bit>\n#include <chrono>\n#include <cmath>\n#include <cstdint>\n#include <cstdlib>\n#include <cstring>\n#include <ctime>\n#include <iostream>\n#include <limits>\n#include <random>\n#include <string>\n#include <string_view>\n#include <sys/mman.h>\n#include <unistd.h>\n#include <vector>\n'
glue='''struct HuffmanCode {std::uint32_t bits; std::uint8_t width;};
'''
func='''std::size_t encoded_len(std::string_view s){std::size_t bits=0;for(unsigned char c:s)bits+=HuffmanCodes[c].width;return(bits+7)/8;}
void encode(std::string_view s,std::uint8_t* dst){RuntimeHuffmanWriter writer{dst};for(unsigned char c:s){auto [code,width]=HuffmanCodes[c];writer.append(code,width);}writer.finish();}
'''
pathlib.Path(sys.argv[2]).write_text(headers+glue+table+writers+func+literal+'\nint main(int argc,char**argv){return literal_main(argc,argv);}\n')
