#include "CentralCache.h"
#include "PageCache.h"

CentralCache CentralCache::_sInst;

ObjectPool<Span> SpanList::_spanPool_SpanList;

Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
    
    //先将 Central Cache 的桶锁解开，其他线程有归还空间的需求
    list._mtu.unlock();
    //此时 Spanlist 已经为空，需要向 PageCache 申请
    PageCache::GetInstance()->_pageMtx.lock();
    Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
    newSpan->_isUse = true;
    newSpan->_objSize = size;   //记录分割对象的大小
    PageCache::GetInstance()->_pageMtx.unlock();
    //从 PageCache 中获得的是一整个 Span，需要分割成小块塞入自由链表中
    
    char* start = (char*)(newSpan->_pageId << PAGE_SHIFT);  //使用页号去计算 Span 的起始地址
    size_t bytes = newSpan->_n << PAGE_SHIFT;
    char* end = start + bytes;

    //将第一块先切出，链入自由链表中
    newSpan->_freelist = start;
    start += size;
    void* tail = newSpan->_freelist;

    while (start < end)
    {
        ObjNext(tail) = start;
        tail = ObjNext(tail);
        start += size;
    }

    ObjNext(tail) = nullptr; //没有置空，踩坑

    list._mtu.lock();
    list.PushFront(newSpan);

    return newSpan;
}

size_t CentralCache::FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size)
{
    size_t index = SizeClass::Index(size);
    _spanlists[index]._mtu.lock();         //每个桶里都有一个锁，只对桶里的锁进行申请，提高并发效率
    Span* span = GetOneSpan(_spanlists[index], size);
    assert(span);
    assert(span->_freelist);

    //从 span 中获取 batchNum 个对象
    //如果不够 batchNum 个，返回尽量多个
    start = span->_freelist;
    end = start;
    size_t actualNum = 1;     //至少会返回一个对象
    size_t i = 0;
    while (i < batchNum - 1 && ObjNext(end) != nullptr)
    {
        end = ObjNext(end);
        i++;
        actualNum++;
    }
    span->_freelist = ObjNext(end);
    ObjNext(end) = nullptr;
    span->_useCount += actualNum;
    _spanlists[index]._mtu.unlock();
    return actualNum;
}

void CentralCache::RealeaseListToSpan(void* start, size_t byte_size)
{
    int index = SizeClass::Index(byte_size);
    _spanlists[index]._mtu.lock();
    while (start)
    {
        Span* span = PageCache::GetInstance()->MapObjectToSpan(start); //获取对应页号的 Span 地址
        void* next = ObjNext(start);
        ObjNext(start) = span->_freelist;
        span->_freelist = start;
        span->_useCount--;
        
        if (span->_useCount == 0)  //如果 Span 的空间都已经被悉数归还
        {
            _spanlists[index].Erase(span);
            span->_next = nullptr;
            span->_prev = nullptr;
            span->_freelist = nullptr;

            //此时可以把桶锁解开，因为 Page Cache 中的操作不会影响同，便于别的线程归还和申请空间
            _spanlists[index]._mtu.unlock();

            PageCache::GetInstance()->_pageMtx.lock();
            PageCache::GetInstance()->RealeaseSpanToPageCache(span);
            PageCache::GetInstance()->_pageMtx.unlock();

            _spanlists[index]._mtu.lock();
        }

        start = next;
    }
    _spanlists[index]._mtu.unlock();
}