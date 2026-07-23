#pragma once
#include "Comm.h"
#include "ObjectPool.h"
#include "PageMap.h"

class PageCache
{
public:
    static PageCache* GetInstance() { return &_sInst; }

    Span* NewSpan(size_t k);
    std::mutex _pageMtx;

    Span* MapObjectToSpan(void* obj);
    void RealeaseSpanToPageCache(Span* span);

    static PageCache _sInst;

private:
    SpanList _spanLists[NPAGES];
    ObjectPool<Span> _spanPool;

#ifdef __LP64__
    TCMalloc_PageMap3<64 - PAGE_SHIFT> _idSpanMap;   // 64位：51 层
#else
    TCMalloc_PageMap1<32 - PAGE_SHIFT> _idSpanMap;   // 32位：19 层
#endif

    PageCache() {}
    PageCache(const PageCache&) = delete;
};