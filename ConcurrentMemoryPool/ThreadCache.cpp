#include "Comm.h"
#include "ThreadCache.h"
#include "CentralCache.h"
thread_local ThreadCache* pTLSThreadCache = nullptr;


void* ThreadCache::Allocate(size_t size)
{
    assert(size < MAX_BYTES);
    size_t alignsize = SizeClass::RoundUp(size);
    size_t index = SizeClass::Index(size);

    if (!_freeList[index].Empty())
    {
        return _freeList[index].Pop();
    }
    else
    {
        //从中心缓存获取数据
        return FetchFromCentralCache(index, alignsize);  //踩坑，一开始传入的不是 alignsize，导致读出了垃圾值
    }
}

void ThreadCache::Deallocate(void* ptr, size_t size) //归还空间
{
    assert(ptr);  //归还的空间不能为空指针
    assert(size <= MAX_BYTES);  //归还空间的大小不能超过 MAX_BYTES
    size_t index = SizeClass::Index(size);
    _freeList[index].Push(ptr);
 
    if (_freeList[index].Size() >= _freeList[index].MaxSize()) //如果自由链表的长度大于了一次批量申请的数量
    {
        ListTooLong(_freeList[index], size);
    }
}

void ThreadCache::ListTooLong(FreeList& list, size_t size)
{
    void* start = nullptr;
    void* end = nullptr;
    list.PopRange(start, end, list.MaxSize());

    CentralCache::GetInstance()->RealeaseListToSpan(start, size);
}

void* ThreadCache::FetchFromCentralCache(size_t index, size_t size) //从中心缓存获取数据
{
    //慢开始反馈调节算法
    //一开始不会批量向 central cache 要太多，因为可能会用不完
    //如果你不要这个 size 大小内存需求，那么 batchNum 就会不断增长，直到上限
    //size 越大，一次向 central cache 要的 batchNum 就越小
    //size 越小，一次向 central cache 要的 batchNum 就越大
    size_t batchNum = std::min(SizeClass::NumMoveSize(size), _freeList[index].MaxSize());
    if (batchNum == _freeList[index].MaxSize())
        _freeList[index].MaxSize()++;
    
    void* start = nullptr; //输出型参数
    void* end = nullptr;
    size_t actualNum = CentralCache::GetInstance()->FetchRangeObj(start, end, batchNum, size);
    assert(actualNum > 0);

    if (actualNum == 1)
    {
        assert(start == end);
        return start;
    }
    else
    {
        _freeList[index].PushRange(ObjNext(start), end, actualNum - 1);  //获取的第一个节点需要返回，不链入自由链表中
        return start;
    }

    return nullptr;
}

