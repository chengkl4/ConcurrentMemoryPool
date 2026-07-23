#include "Comm.h"

class ThreadCache
{
public:
    void* Allocate(size_t size); //根据变量字节数大小申请空间
    void Deallocate(void* ptr, size_t size); //归还空间
    void* FetchFromCentralCache(size_t index, size_t size); //从中心缓存获取数据
    void ListTooLong(FreeList& list, size_t size);   //自由链表过长，将多余空间返还给 Central Cache
    private:
    FreeList _freeList[NFREELIST];
};

extern thread_local ThreadCache* pTLSThreadCache;