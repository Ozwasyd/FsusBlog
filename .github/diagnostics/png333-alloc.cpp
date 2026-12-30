// Diagnostic allocation-request counter; timing binaries do not link this file.
#include <cstddef>
#include <cstdlib>
#include <new>
namespace {
thread_local bool active=false;
thread_local std::size_t bytes=0,count=0;
void* alloc(std::size_t n) {
    void* p=std::malloc(n?n:1);
    if(!p)throw std::bad_alloc{};
    if(active){bytes+=n;++count;}
    return p;
}
}
void* operator new(std::size_t n){return alloc(n);}
void* operator new[](std::size_t n){return alloc(n);}
void operator delete(void* p)noexcept{std::free(p);}
void operator delete[](void* p)noexcept{std::free(p);}
void operator delete(void* p,std::size_t)noexcept{std::free(p);}
void operator delete[](void* p,std::size_t)noexcept{std::free(p);}
extern "C" void fsus_alloc_start(){bytes=count=0;active=true;}
extern "C" void fsus_alloc_stop(std::size_t* b,std::size_t* c){active=false;*b=bytes;*c=count;}
