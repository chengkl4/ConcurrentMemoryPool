#pragma once
#include "Comm.h"
#include "ThreadCache.h"
#include "ObjectPool.h"
#include "PageCache.h"

static void* ConcurrentAlloc(size_t size)
{
    if (size > MAX_BYTES)  //若申请空间大于 256KB 直接向 Page Cache 申请
    {
        size_t alignsize = SizeClass::RoundUp(size);
        size_t kpage = alignsize >> PAGE_SHIFT;
        
        PageCache::GetInstance()->_pageMtx.lock();
        Span* span = PageCache::GetInstance()->NewSpan(kpage);
        span->_objSize = size;
        PageCache::GetInstance()->_pageMtx.unlock();
        
        void* ptr = (void*)(span->_pageId << PAGE_SHIFT);
        return ptr;
    }
    else  //这里注意逻辑关系
    {
        if (pTLSThreadCache == nullptr)
        {
            static ObjectPool<ThreadCache> tcPool; //设置为静态变量，全局只有一个
            pTLSThreadCache = tcPool.New();
        }

        return pTLSThreadCache->Allocate(size);
    }
}

static void ConcurrentFree(void* ptr)
{
    Span* span = PageCache::GetInstance()->MapObjectToSpan(ptr);
    size_t size = span->_objSize;
    
    if (size > MAX_BYTES)
    {   
        PageCache::GetInstance()->_pageMtx.lock();
        PageCache::GetInstance()->RealeaseSpanToPageCache(span);
        PageCache::GetInstance()->_pageMtx.unlock();
    }
    else
    {
        assert(pTLSThreadCache);
        pTLSThreadCache->Deallocate(ptr, size);
    }
}

