#pragma once
#include <iostream>

template<class T>
class ObjectPool
{
public:
    T* New()
    {
        T* obj = nullptr;

        //优先将换回来的空间内存进行分配
        if (_freelist != nullptr)
        {
            void* next = *(void**)_freelist;
            obj = (T*)_freelist;
            _freelist = next;
        }
        else
        {
            if (_remainBytes < sizeof(T))
            {
                _memory = (char*)malloc(1024 * 128);
                _remainBytes = 1024 * 128;
                if (_memory == nullptr)
                {
                    throw std::bad_alloc();  //缺少括号
                }
            }
            
            obj = (T*)_memory;
            size_t obj_Size = sizeof(void*) > sizeof(T) ? sizeof(void*) : sizeof(T);
            _memory += obj_Size;
            _remainBytes -= obj_Size;
        }
        
        new(obj)T;
        return obj;
    }

    void Delete(T* obj)
    {
        obj->~T();
        *(void**)obj = _freelist;
        _freelist = obj;
    }
private:
    char* _memory = nullptr;
    int _remainBytes = 0;
    void* _freelist = nullptr;
};