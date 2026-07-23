# 高并发内存池 - central cache 回收内存
接下来我们从 Thread Cache 层中进入到 Central Cache 层中完善回收内存的逻辑。

对于从 Thread Cache 中截取的自由链表，我们怎么处理呢？

要清楚一点，自由链表中的空间**可能属于不同的 Span**，我们要归还到它归属的 Span 中，问题是现在**如何确定它属于哪个 Span 呢**？

**答案就藏在地址中**！我们在 Span 中记录了它的页号，在计算机系统中，地址分配是由页为单位的，如果我们能确定地址属于哪个页，计算出它归属的页号，再去查找对应的 Span，就可以正确归还。

所以具体的操作就是**右移 PAGE_SHIFT 位**，去屏蔽它的页内偏移量，算出页号。
>PAGE_SHIFT 是页框大小为 2 的几次幂，这里我们假设页框大小为 8KB，所以为 13

但是现在有新的问题出现了：**难道我们每次都要遍历 Central Cache 桶中的 Span，去确定页号么**？那最终的时间复杂度为 ``O(n^2)``，这显然不能接受。

我们需要一种映射关系，让我们尽量使用 ``O(1)`` 的时间复杂度就可以查到对应的 Span，自然想到了哈希表 unordered_map，那**将它定义在哪一层呢**，Central Cache 还是 Page Cache 呢？定义在 Page Cache 中，因为后续在 Page Cache 层中也要根据哈希表进行操作，到那时我们再进行讲解。

所以 Page Cache 的实现中**要添加进哈希表**：
```cpp
class PageCache
{
public:
    static PageCache* GetInstance()
    {
        return &_sInst;
    }

    Span* NewSpan(size_t k); //要的 Span 长度为几页
    
    std::mutex _pageMtx;  //桶锁在 PageCache 中是行不通的，需要整体上锁

    static PageCache _sInst;
private:
    SpanList _spanLists[NPAGES];
    std::unordered_map<PAGE_ID, Span*> _idSpanMap;   //记录页号和对应起始地址的哈希表
    PageCache()
    {}
    PageCache(const PageCache&) = delete;
};
```
在将哈希表定义后，我们还需确定**什么时候将 Span 添加进哈希表中**？

哈希表一定是 Central Cache 层进行调用查找，那意味着**不分配给 Central Cache 层中的 Span 进入哈希表中无意义**，所以是在分割 Span 时，将要分配给 Central Cache 层的 Span 推入哈希表中。

那对于**占据多页的 Span 怎么操作呢**？

又时 Span 的大小可能不止为一页，它可能跨越多个页号，所以需要**将他的所有页号都指向它的地址**，这就是解决多页 Span 的方法。

在将疑惑解开后，我们便可以对 NewSpan() 函数进行改造：
```cpp

Span* PageCache::NewSpan(size_t k)
{
    assert(k > 0 && k < NPAGES);
    //先检查第 k 个桶中是否还有 Span
    if (!_spanLists[k].Empty())
        return _spanLists[k].PopFront();  //猜的第三个坑，没有加上 [k]
    
    //走到这里说明桶中为空，要遍历 Page Cache 是否有大页 Span 可分割
    for (int i = k; i < NPAGES; i++)
    {
        if (!_spanLists[i].Empty())    
        {
            Span* spanN = _spanLists[i].PopFront();
            Span* spanK = new Span;                 //踩的第一个坑，没有申请空间，野指针直接使用

            spanK->_pageId = spanN->_pageId;
            spanK->_n = k;
            
            spanN->_pageId += k;
            spanN->_n -= k;
            
            _spanLists[spanN->_n].PushFront(spanN);  //踩的第三个坑，把 spanK 挂上去了
            
            //将要分配给 Thread Cache 的 Span 建立页号和地址的映射，方便归还时寻找对应地址
            for (int i = 0; i < spanK->_n; i++)
            {
                _idSpanMap[spanK->_pageId + i] = spanK; //添加进哈希表中
            }
            return spanK;
        }
    }

    //走到这里说明也没有大页 Span，所以此时需要向堆申请空间
    Span* bigSpan = new Span;
    void* ptr = SystemAlloc(NPAGES - 1);      //申请一个最大页数的 Span
    bigSpan->_pageId = (PAGE_ID)ptr >> PAGE_SHIFT;  //踩的第二个坑，左移右移逻辑踩坑
    bigSpan->_n = NPAGES - 1;

    _spanLists[bigSpan->_n].PushFront(bigSpan);
    
    return NewSpan(k);  //递归调用自己，此时一定有大页 Span 可供分割
}
```

哈希表的部分解决，还有一个问题，Page Cache 还需实现从地址到页号的转换，因为将哈希表定义在了 Page Cache 层中，还需实现一个转换函数 MapObjectToSpan()，将自由链表地址传入，传回 Span 的地址。

```cpp
Span* MapObjectToSpan(void* obj); //实现页号到 Span 地址的转化
```

代码实现：
```cpp
Span* PageCache::MapObjectToSpan(void* obj)
{
    PAGE_ID id = ((PAGE_ID)obj >> PAGE_SHIFT);
    auto ret = _idSpanMap.find(id);
    if (ret != _idSpanMap.end())
    {
        return ret->second;
    }
    else
    {
        assert(false);   //如果找不到直接断言，因为分配出的内存一定会被记录在哈希表中，说明代码逻辑出现错误
        return nullptr;
    }
}
```

那现在我们就可以回到 Central Cache 层中继续梳理逻辑：

在获取 Span 的地址后，便**将空间插入它的自由链表中归还空间**，我们还在 Span 中定义过一个 _useCount 参数，使它 `--`，体现归还一个空间，循环遍历需要归还的自由链表，不断归还，直至为 nullptr。

**不要忘记上桶锁**，因为会对 SpanList 中的 Span 的结构发生改变。

代码实现：

```cpp
void CentralCache::RealeaseListToSpan(void* start, size_t byte_size)
{
    int index = SizeClass::Index(byte_size);
    _spanlists[index]._mtu.lock();  //不要忘记上桶锁，会对 Span 结构进行改变
    while (start)
    {
        Span* span = PageCache::GetInstance()->MapObjectToSpan(start); //获取对应页号的 Span 地址
        void* next = ObjNext(start);
        ObjNext(start) = span->_freelist;
        span->_freelist = start;
        span->_useCount--;
        start = next;
    }
    _spanlists[index]._mtu.unlock();
}
```

那这个**函数真的就到此结束了么**？并没有，其中不用的 Span 应该被归还到 Page Cache 层中，但**满足什么条件下，该 Span 才应该被归还呢**？

我们记录了每个 Span 的 _useCount，当它为 0 时，说明此时**它的空间没有一个被分配到 Thread Cache 中**，它是完整的，没有使用的，所以此时它就应该被归还到 Page Cache 层中。

此时 Page Cahce 层中将归还函数命名为 RealeaseSpanToPageCache()。

```cpp
void RealeaseSpanToPageCache(Span* span); //将 Span 归还到 PageCache 中
```

不要忘记在调用此函数时，**将整个 Page Cache 上锁**。同样的在调用此函数时，**将 Central Cache 的桶锁解开**，因为此时并不会影响 SpanList 的结构，其他线程可能有归还与申请的请求，他们仍要使用。

所以最后 Central Cache 的回收函数实现：

```cpp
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
```

下一篇文章我们会进入 Page Cache 中去实现回收函数的逻辑，我们下一篇文章见。