#pragma once
#include "Comm.h"
#include "ObjectPool.h"

class CentralCache  //单例模式
{
public:
    static CentralCache* GetInstance()
    {
        return &_sInst;
    }

    size_t FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size);
    Span* GetOneSpan(SpanList& list, size_t size);
    void RealeaseListToSpan(void* start, size_t byte_size);

    static CentralCache _sInst;

    private:
    CentralCache()
    {}

    CentralCache(const CentralCache& Cc) = delete;
    SpanList _spanlists[NFREELIST];   //和 ThreadCache 的自由链表是一一对应的
};