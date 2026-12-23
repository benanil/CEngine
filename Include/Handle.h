#ifndef HANDLE_H
#define HANDLE_H

#include "Common.h"
#include "Memory.h"

// (generation << 16) | slot. for cpu code that stores a reference, gpu data and hot loops keep raw indices.
// 0 is never a valid handle
typedef u32 BundleHandle;
typedef u32 LightHandle;
typedef u32 ProbeHandle;

// one serial for every handle, so a handle of a destroyed or reloaded scene does not validate against
// the next one. never 0, wraps after 65535. implemented in Scene.c, main thread only
u16 Handle_NextGen(void);

static inline u32 Handle_Make(u32 slot, u32 gen) { return (gen << 16) | slot; }
static inline u32 Handle_Slot(u32 handle) { return handle & 0xFFFFu; }
static inline u32 Handle_Gen(u32 handle)  { return handle >> 16; }

// stable handles over a dense array whose elements shift down on removal. the list holds no count,
// the owner passes the count of its array
#define HANDLE_LIST_CAPACITY 256u

typedef struct HandleList_
{
    u16 gen[HANDLE_LIST_CAPACITY];   // by slot, 0 = free
    u16 dense[HANDLE_LIST_CAPACITY]; // slot -> dense index
    u16 slot[HANDLE_LIST_CAPACITY];  // dense index -> slot
} HandleList;

// handle for the element about to be appended at dense index count. out: 0 when full
static inline u32 HandleList_Push(HandleList* list, u32 count)
{
    if (count >= HANDLE_LIST_CAPACITY) return 0u;
    for (u32 s = 0; s < HANDLE_LIST_CAPACITY; s++)
    {
        if (list->gen[s]) continue;
        list->gen[s]     = Handle_NextGen();
        list->dense[s]   = (u16)count;
        list->slot[count] = (u16)s;
        return Handle_Make(s, list->gen[s]);
    }
    return 0u;
}

// out: dense index, -1 when the handle is stale or 0
static inline s32 HandleList_Index(const HandleList* list, u32 handle)
{
    u32 s = Handle_Slot(handle);
    if (!handle || s >= HANDLE_LIST_CAPACITY || list->gen[s] != Handle_Gen(handle)) return -1;
    return (s32)list->dense[s];
}

// handle of a live dense element, index must be below the owner's count
static inline u32 HandleList_At(const HandleList* list, u32 index)
{
    u32 s = list->slot[index];
    return Handle_Make(s, list->gen[s]);
}

// call with the count from before the removal, the owner shifts its array the same way
static inline void HandleList_Remove(HandleList* list, u32 count, u32 index)
{
    list->gen[list->slot[index]] = 0u;
    for (u32 i = index + 1u; i < count; i++)
    {
        u16 s = list->slot[i];
        list->slot[i - 1u] = s;
        list->dense[s] = (u16)(i - 1u);
    }
}

// fresh handles for elements 0..count-1, after the array was filled directly (scene load)
static inline void HandleList_Reset(HandleList* list, u32 count)
{
    MemsetZero(list, sizeof(*list));
    for (u32 i = 0; i < count && i < HANDLE_LIST_CAPACITY; i++)
        HandleList_Push(list, i);
}

#endif // HANDLE_H
