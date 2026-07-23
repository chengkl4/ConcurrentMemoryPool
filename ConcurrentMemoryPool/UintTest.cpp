#include "Comm.h"
#include "ConcurrentAlloc.h"
void Alloc1()
{
    void* ptr1 = ConcurrentAlloc(1);
    void* ptr2 = ConcurrentAlloc(2);
    void* ptr3 = ConcurrentAlloc(3);
    void* ptr4 = ConcurrentAlloc(4);
    void* ptr5 = ConcurrentAlloc(5);
    void* ptr6 = ConcurrentAlloc(6);
    void* ptr7 = ConcurrentAlloc(7);
    void* ptr8 = ConcurrentAlloc(8);


    ConcurrentFree(ptr1);
    ConcurrentFree(ptr2);
    ConcurrentFree(ptr3);
    ConcurrentFree(ptr4);
    ConcurrentFree(ptr5);
    ConcurrentFree(ptr6);
    ConcurrentFree(ptr7);
    ConcurrentFree(ptr8);


    return;
}

void Alloc2()
{
    for (int i = 0; i < 5; i++)
        void* ptr = ConcurrentAlloc(7);
}

void Thread()
{
    std::thread t1(Alloc1);
    std::thread t2(Alloc1);
    t1.join();
    t2.join();
}

void BigAlloc()
{
    void* p1 = ConcurrentAlloc(1025 * 1024);
    ConcurrentFree(p1);

    void* p2 = ConcurrentAlloc(129 * 1024);
    ConcurrentFree(p2);
}

// int main()
// {
//     //BigAlloc();
//     //Thread();
//     Alloc1();
//     //Alloc2();
//     return 0;
// }