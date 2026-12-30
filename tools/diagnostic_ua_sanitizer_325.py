import sys,pathlib
root=pathlib.Path('.')
source=(root/'src/http_public/traffic_analytics.cpp').read_text()
context=(root/'src/http_public/server_context.cppm').read_text()
defs=context[context.index('enum class TrafficDevice'):context.index('struct TrafficReferrerInfo')]+context[context.index('struct TrafficClientInfo'):context.index('struct TrafficObservation')]
dfa=source[source.index('[[nodiscard]] constexpr char ascii_lower'):source.index('[[nodiscard]] bool is_valid_region_code')]
cls=source[source.index('namespace {\nstruct UserAgentCache'):source.index('// =============================================================================\n// TrafficRegionMatcher')]
probe=pathlib.Path(sys.argv[1]).read_text().replace('import std;\nimport fsus.server.context;','')
headers='#include <algorithm>\n#include <array>\n#include <chrono>\n#include <cmath>\n#include <cstdint>\n#include <cstdlib>\n#include <cstring>\n#include <ctime>\n#include <emmintrin.h>\n#include <initializer_list>\n#include <iostream>\n#include <limits>\n#include <random>\n#include <string>\n#include <string_view>\n#include <vector>\n'
pathlib.Path(sys.argv[2]).write_text(headers+'namespace fsus::server {\n'+defs+'namespace {\n'+dfa+'}\n'+cls+'}\n'+probe)
