#include "PageCache.h"

PageCache PageCache::_sInst;

Span* PageCache::NewSpan(size_t k)
{
    assert(k > 0);
    //先检查第 k 个桶中是否还有 Span
    
    if (k > NPAGES - 1)
    {
        void* ptr = SystemAlloc(k);
        Span* span = _spanPool.New();
        span->_pageId = (PAGE_ID)ptr >> PAGE_SHIFT;
        span->_n = k;
        _idSpanMap.Ensure(span->_pageId, 1);   // <-- 新增
        _idSpanMap.set(span->_pageId, span);
        return span;
    }
    
    
    if (!_spanLists[k].Empty())
    {
        Span* spanK = _spanLists[k].PopFront();
        _idSpanMap.Ensure(spanK->_pageId, spanK->_n);  // <-- 新增
        for (int i = 0; i < spanK->_n; i++)
        {
            _idSpanMap.set(spanK->_pageId + i, spanK);
        }
        return spanK;
    }
        
    
    //走到这里说明桶中为空，要遍历 Page Cache 是否有大页 Span 可分割
    for (int i = k; i < NPAGES; i++)
    {
        if (!_spanLists[i].Empty())    
        {
            Span* spanN = _spanLists[i].PopFront();
            Span* spanK = _spanPool.New();                 //踩的第一个坑，没有申请空间，野指针直接使用

            spanK->_pageId = spanN->_pageId;
            spanK->_n = k;
            
            spanN->_pageId += k;
            spanN->_n -= k;
            
            _spanLists[spanN->_n].PushFront(spanN);  //踩的第三个坑，把 spanK 挂上去了
            
            //将 SpanN 的首页号和末页号存入哈希表中，方便归还合并
            //_idSpanMap[spanN->_pageId] = spanN;                  //这里踩坑，把 SpanK 挂上去了
            //_idSpanMap[spanN->_pageId + spanN->_n - 1] = spanN;

            _idSpanMap.Ensure(spanN->_pageId, spanN->_n);      // <-- 新增
            _idSpanMap.set(spanN->_pageId, spanN);
            _idSpanMap.set(spanN->_pageId + spanN->_n - 1, spanN);


            //将要分配给 Thread Cache 的 Span 建立页号和地址的映射，方便归还时寻找对应地址
            _idSpanMap.Ensure(spanK->_pageId, spanK->_n);      // <-- 新增
            for (int i = 0; i < spanK->_n; i++)
            {
                _idSpanMap.set(spanK->_pageId + i, spanK);
            }

            return spanK;
        }
    }

    //走到这里说明也没有大页 Span，所以此时需要向堆申请空间
    Span* bigSpan =  _spanPool.New();
    void* ptr = SystemAlloc(NPAGES - 1);      //申请一个最大页数的 Span
    bigSpan->_pageId = (PAGE_ID)ptr >> PAGE_SHIFT;  //踩的第二个坑，左移右移逻辑踩坑
    bigSpan->_n = NPAGES - 1;

    _spanLists[bigSpan->_n].PushFront(bigSpan);
    
    return NewSpan(k);  //递归调用自己，此时一定有大页 Span 可供分割
}

Span* PageCache::MapObjectToSpan(void* obj)
{
    // std::unique_lock<std::mutex> lock(_pageMtx);  //RAII 风格
    PAGE_ID id = ((PAGE_ID)obj >> PAGE_SHIFT);
    // auto ret = _idSpanMap.find(id);
    // if (ret != _idSpanMap.end())
    // {
    //     return ret->second;
    // }
    // else
    // {
    //     assert(false);   //如果找不到直接断言，因为分配出的内存一定会被记录在哈希表中，说明代码逻辑出现错误
    //     return nullptr;
    // }

    auto ret = (Span*)_idSpanMap.get(id);
    assert(ret != nullptr);
    return ret;
}

void PageCache::RealeaseSpanToPageCache(Span* span)
{
    if (span->_n > NPAGES - 1)
    {
        void* ptr = (void*)(span->_pageId << PAGE_SHIFT);
        size_t kpage = span->_n;
        SystemFree(ptr, kpage);
        _spanPool.Delete(span);

        return;
    }
    while (1) //不断尝试合并
    {
        //对 Span 前后的页尝试合并，解决外碎片问题
        PAGE_ID prevId = span->_pageId - 1;    //前一个 Span 的末尾页号
        // auto ret = _idSpanMap.find(prevId);
        
        // if (ret == _idSpanMap.end()) //不存在于哈希表中
        // {
        //     break;
        // }

        auto ret = (Span*)_idSpanMap.get(prevId);
        if (ret == nullptr)
        {
            break;
        }

        Span* prevSpan = ret;
        if (prevSpan->_isUse == true) //Span 仍在被使用无法合并
        {
            break;
        }

        if (prevSpan->_n + span->_n > NPAGES - 1)
        {
            break;
        }
        
        span->_pageId = prevSpan->_pageId;
        span->_n += prevSpan->_n;

        _spanLists[prevSpan->_n].Erase(prevSpan);  //将其从 PageCache 的桶中删去，以免被申请

        _spanPool.Delete(prevSpan);  //将此对象的空间释放，而不是释放掉它所指向的空间
        //此时代码会不断向前合并，因为是死循环，知道不满足条件跳出
    }
    
    while (1)
    {
        PAGE_ID nextId = span->_pageId + span->_n;  //这里踩坑，多加了一个 1
        // auto ret = _idSpanMap.find(nextPage);

        // if (ret == _idSpanMap.end())
        // {
        //     break;
        // }
    
        auto ret = (Span*)_idSpanMap.get(nextId);

        if (ret == nullptr)
        {
            break;
        }

        Span* nextSpan = ret;
        if (nextSpan->_isUse == true)
        {
            break;
        }
        
        if (span->_n + nextSpan->_n > NPAGES - 1)
        {
            break;
        }
    
        span->_n += nextSpan->_n;

        _spanLists[nextSpan->_n].Erase(nextSpan);

        _spanPool.Delete(nextSpan);
    }

    span->_isUse = false;
    _spanLists[span->_n].PushFront(span);
    // _idSpanMap[span->_pageId] = span;
    // _idSpanMap[span->_pageId + span->_n - 1] = span;
    _idSpanMap.Ensure(span->_pageId, span->_n);         // <-- 新增
    _idSpanMap.set(span->_pageId, span);
    _idSpanMap.set(span->_pageId + span->_n - 1, span);
}