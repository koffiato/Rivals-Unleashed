// SPDX-License-Identifier: MIT
#include "frostbite/Types.h"

namespace fb
{

MemoryArena* s_levelArena      = reinterpret_cast<MemoryArena*>(0x141C929D0);
UpdateManagers* g_updateManagers = reinterpret_cast<UpdateManagers*>(0x141CF5CB0);
CameraManager** g_cameraManager  = reinterpret_cast<CameraManager**>(0x141D0C7D0);

template <>
ProxyPropertyWriter<float>::ProxyPropertyWriter()
{
    __vftable    = reinterpret_cast<void**>(0x14152E268);
    m_source     = nullptr;
    m_propertyId = 0;
    m_index      = 0;
    m_value      = 0.0f;
    m_writer     = PropertyWriter<float>();
}

template <>
void ProxyPropertyWriter<float>::operator=(const float& value)
{
    auto native = reinterpret_cast<void(__fastcall*)(ProxyPropertyWriter<float>*, const float&)>(0x1407B7270);
    native(this, value);
}

template <>
ProxyPropertyWriter<LinearTransform>::ProxyPropertyWriter()
{
    __vftable    = reinterpret_cast<void**>(0x141540490);
    m_source     = nullptr;
    m_propertyId = 0;
    m_index      = 0;
    m_value      = LinearTransform(LinearTransform::Identity);
    m_writer     = PropertyWriter<LinearTransform>();
}

template <>
void ProxyPropertyWriter<LinearTransform>::operator=(const LinearTransform& value)
{
    auto native = reinterpret_cast<void(__fastcall*)(ProxyPropertyWriter<LinearTransform>*, const LinearTransform&)>(0x14081A610);
    native(this, value);
}

} // namespace fb

void* operator new(size_t sz, const fb::MemoryArena& arena)
{
    auto native = reinterpret_cast<void*(__fastcall*)(size_t, const fb::MemoryArena&)>(0x1401456A0);
    return native(sz, arena);
}
