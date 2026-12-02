#include "stack.h"

#include <cstddef>

#include "corerror.h"

#ifndef _countof
#define _countof(array) (sizeof(array) / sizeof((array)[0]))
#endif

constexpr size_t kMaxGenericParams = 256;

static std::wstring FromMetadata(const WCHAR* s)
{
    if (s == nullptr)
    {
        return std::wstring();
    }
    if (sizeof(WCHAR) == sizeof(wchar_t))
    {
        return std::wstring(reinterpret_cast<const wchar_t*>(s));
    }

    std::wstring out;
    for (const WCHAR* p = s; *p != 0; ++p)
    {
        char32_t c = static_cast<char32_t>(*p);
        if (c >= 0xD800 && c <= 0xDBFF && p[1] >= 0xDC00 && p[1] <= 0xDFFF)
        {
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<char32_t>(p[1]) - 0xDC00);
            ++p;
        }
        out.push_back(static_cast<wchar_t>(c));
    }
    return out;
}

class MetaDataHolder
{
public:
    MetaDataHolder(ICorProfilerInfo2* info, ModuleID moduleId)
    {
        if (FAILED(info->GetModuleMetaData(moduleId, ofRead, IID_IMetaDataImport2, reinterpret_cast<IUnknown**>(&import_))))
        {
            import_ = nullptr;
        }
    }
    ~MetaDataHolder()
    {
        if (import_)
        {
            import_->Release();
        }
    }
    MetaDataHolder(const MetaDataHolder&) = delete;
    MetaDataHolder& operator=(const MetaDataHolder&) = delete;

    IMetaDataImport2* get() const
    {
        return import_;
    }
    IMetaDataImport2* operator->() const
    {
        return import_;
    }
    explicit operator bool() const
    {
        return import_ != nullptr;
    }

private:
    IMetaDataImport2* import_ = nullptr;
};

static std::wstring Angle(const std::vector<std::wstring>& items)
{
    if (items.empty())
    {
        return L"";
    }
    std::wstring out = L"<";
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i > 0)
        {
            out += L", ";
        }
        out += items[i];
    }
    out += L">";
    return out;
}

static std::wstring StripArity(const std::wstring& name)
{
    auto tick = name.find(L'`');
    return tick == std::wstring::npos ? name : name.substr(0, tick);
}

static std::wstring TypeDefLocalName(IMetaDataImport2* import, mdTypeDef typeDef)
{
    WCHAR buf[1024] = {};
    ULONG len = 0;
    DWORD flags = 0;
    mdToken extends = 0;
    if (FAILED(import->GetTypeDefProps(typeDef, buf, _countof(buf), &len, &flags, &extends)))
    {
        return L"<unknown>";
    }
    return StripArity(FromMetadata(buf));
}

static std::vector<std::wstring> GenericParamNames(IMetaDataImport2* import, mdToken owner)
{
    std::vector<std::wstring> names;
    HCORENUM en = nullptr;
    mdGenericParam params[32];
    for (;;)
    {
        ULONG got = 0;
        if (FAILED(import->EnumGenericParams(&en, owner, params, _countof(params), &got)) || got == 0)
        {
            break;
        }
        for (ULONG i = 0; i < got; ++i)
        {
            WCHAR buf[256] = {};
            ULONG seq = 0;
            ULONG len = 0;
            mdToken ownerOut = 0;
            DWORD flags = 0;
            DWORD reserved = 0;
            if (SUCCEEDED(import->GetGenericParamProps(params[i], &seq, &flags, &ownerOut, &reserved, buf, _countof(buf), &len)) && seq < kMaxGenericParams)
            {
                if (names.size() <= seq)
                {
                    names.resize(seq + 1);
                }
                names[seq] = FromMetadata(buf);
            }
        }
    }
    if (en)
    {
        import->CloseEnum(en);
    }
    return names;
}

static std::wstring NestedName(IMetaDataImport2* import, mdTypeDef typeDef, const std::vector<std::wstring>& args, bool definition)
{
    std::vector<mdTypeDef> chain;
    mdTypeDef current = typeDef;
    while (current != mdTypeDefNil && chain.size() < 32)
    {
        chain.push_back(current);
        mdTypeDef enclosing = mdTypeDefNil;
        if (FAILED(import->GetNestedClassProps(current, &enclosing)))
        {
            break;
        }
        current = enclosing;
    }

    std::wstring result;
    size_t consumed = 0;
    for (size_t i = chain.size(); i-- > 0;)
    {
        std::vector<std::wstring> params = GenericParamNames(import, chain[i]);
        std::vector<std::wstring> slice;
        for (size_t k = consumed; k < params.size(); ++k)
        {
            if (definition)
            {
                slice.push_back(params[k]);
            }
            else if (k < args.size())
            {
                slice.push_back(args[k]);
            }
        }
        if (!result.empty())
        {
            result += L"+";
        }
        result += TypeDefLocalName(import, chain[i]) + Angle(slice);
        if (params.size() > consumed)
        {
            consumed = params.size();
        }
    }
    return result;
}

static const wchar_t* PrimitiveTypeName(ULONG et)
{
    switch (et)
    {
    case ELEMENT_TYPE_VOID:
        return L"void";
    case ELEMENT_TYPE_BOOLEAN:
        return L"System.Boolean";
    case ELEMENT_TYPE_CHAR:
        return L"System.Char";
    case ELEMENT_TYPE_I1:
        return L"System.SByte";
    case ELEMENT_TYPE_U1:
        return L"System.Byte";
    case ELEMENT_TYPE_I2:
        return L"System.Int16";
    case ELEMENT_TYPE_U2:
        return L"System.UInt16";
    case ELEMENT_TYPE_I4:
        return L"System.Int32";
    case ELEMENT_TYPE_U4:
        return L"System.UInt32";
    case ELEMENT_TYPE_I8:
        return L"System.Int64";
    case ELEMENT_TYPE_U8:
        return L"System.UInt64";
    case ELEMENT_TYPE_R4:
        return L"System.Single";
    case ELEMENT_TYPE_R8:
        return L"System.Double";
    case ELEMENT_TYPE_I:
        return L"System.IntPtr";
    case ELEMENT_TYPE_U:
        return L"System.UIntPtr";
    case ELEMENT_TYPE_STRING:
        return L"System.String";
    case ELEMENT_TYPE_OBJECT:
        return L"System.Object";
    case ELEMENT_TYPE_TYPEDBYREF:
        return L"System.TypedReference";
    default:
        return nullptr;
    }
}

static std::wstring ClassNameImpl(ICorProfilerInfo2* info, ClassID classId);

static bool ArrayClassParts(ICorProfilerInfo2* info, ClassID classId, std::wstring& base, std::wstring& suffix)
{
    CorElementType elemType = ELEMENT_TYPE_END;
    ClassID elemClass = 0;
    ULONG rank = 0;
    if (info->IsArrayClass(classId, &elemType, &elemClass, &rank) != S_OK)
    {
        return false;
    }

    std::wstring dims = L"[";
    for (ULONG i = 1; i < rank; ++i)
    {
        dims += L",";
    }
    dims += L"]";

    std::wstring innerBase;
    std::wstring innerSuffix;
    if (elemClass != 0 && ArrayClassParts(info, elemClass, innerBase, innerSuffix))
    {
        base = innerBase;
        suffix = dims + innerSuffix;
        return true;
    }

    if (elemType == ELEMENT_TYPE_PTR)
    {
        base = L"<pointer>";
    }
    else if (elemType == ELEMENT_TYPE_FNPTR)
    {
        base = L"<fnptr>";
    }
    else if (elemClass != 0)
    {
        base = ClassNameImpl(info, elemClass);
    }
    else if (const wchar_t* primitive = PrimitiveTypeName(elemType))
    {
        base = primitive;
    }
    else
    {
        base = L"<unknown>";
    }
    suffix = dims;
    return true;
}

static std::wstring ArrayClassName(ICorProfilerInfo2* info, ClassID classId)
{
    std::wstring base;
    std::wstring suffix;
    if (!ArrayClassParts(info, classId, base, suffix))
    {
        return L"<array>";
    }
    return base + suffix;
}

static std::wstring ClassNameImpl(ICorProfilerInfo2* info, ClassID classId)
{
    ModuleID moduleId = 0;
    mdTypeDef typeDef = mdTypeDefNil;
    ClassID parent = 0;
    ULONG32 argCount = 0;

    HRESULT hr = info->GetClassIDInfo2(classId, &moduleId, &typeDef, &parent, 0, &argCount, nullptr);
    if (hr == CORPROF_E_CLASSID_IS_ARRAY)
    {
        return ArrayClassName(info, classId);
    }
    if (FAILED(hr))
    {
        return L"<unknown>";
    }

    std::vector<ClassID> argIds(argCount);
    if (argCount > 0)
    {
        hr = info->GetClassIDInfo2(classId, &moduleId, &typeDef, &parent, argCount, &argCount, argIds.data());
        if (FAILED(hr))
        {
            return L"<unknown>";
        }
    }

    MetaDataHolder import(info, moduleId);
    if (!import)
    {
        return L"<unknown>";
    }

    std::vector<std::wstring> args;
    args.reserve(argIds.size());
    for (ClassID id : argIds)
    {
        args.push_back(ClassNameImpl(info, id));
    }
    return NestedName(import.get(), typeDef, args, false);
}

std::wstring GetClassName(ICorProfilerInfo2* info, ClassID classId)
{
    return ClassNameImpl(info, classId);
}

HRESULT GetFunctionInfo(ICorProfilerInfo2* info, FunctionID functionId, FunctionInfo& out)
{
    out = FunctionInfo{};

    ULONG32 typeArgCount = 0;
    HRESULT hr = info->GetFunctionInfo2(functionId, 0, &out.classId, &out.moduleId, &out.token, 0, &typeArgCount, nullptr);
    if (FAILED(hr))
    {
        return hr;
    }
    std::vector<ClassID> typeArgIds(typeArgCount);
    if (typeArgCount > 0)
    {
        hr = info->GetFunctionInfo2(functionId, 0, &out.classId, &out.moduleId, &out.token, typeArgCount, &typeArgCount, typeArgIds.data());
        if (FAILED(hr))
        {
            return hr;
        }
    }
    for (ClassID id : typeArgIds)
    {
        out.methodTypeArgs.push_back(ClassNameImpl(info, id));
    }

    MetaDataHolder import(info, out.moduleId);
    if (!import)
    {
        return E_FAIL;
    }

    WCHAR nameBuf[512] = {};
    ULONG nameLen = 0;
    mdTypeDef owner = mdTypeDefNil;
    hr = import->GetMethodProps(out.token, &owner, nameBuf, _countof(nameBuf), &nameLen, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (FAILED(hr))
    {
        return hr;
    }

    out.methodName = FromMetadata(nameBuf);
    out.className = out.classId != 0 ? ClassNameImpl(info, out.classId) : NestedName(import.get(), owner, std::vector<std::wstring>(), true);
    return S_OK;
}

std::wstring GetFunctionFullName(const FunctionInfo& fn)
{
    std::wstring name;
    if (!fn.className.empty())
    {
        name = fn.className + L".";
    }
    name += fn.methodName;
    name += Angle(fn.methodTypeArgs);
    return name;
}
