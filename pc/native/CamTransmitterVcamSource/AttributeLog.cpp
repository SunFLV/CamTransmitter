#include "AttributeLog.h"

#include "GuidUtil.h"
#include "InterfaceName.h"
#include "Log.h"

namespace vcam {

void LogAttributeFailure(const char* owner, const GUID* key, HRESULT hr) {
    if (key == nullptr) {
        Log("IMFAttributes[%s]: 无键调用失败 hr=0x%08lX", owner, (unsigned long)hr);
        return;
    }

    char guidText[40] = {};
    GuidToString(*key, guidText);
    const char* name = AttributeName(*key);
    if (name != nullptr) {
        Log("IMFAttributes[%s]: 没有属性 %s %s （hr=0x%08lX）", owner, name, guidText,
            (unsigned long)hr);
    } else {
        // 认不出来的键也照打 GUID —— 名字表不全的时候，这串 GUID
        // 仍然是能拿去搜的**准确**信息，比一个「未知属性」有用得多。
        // （这三行就是这么被认出来的：拿 GUID 去 SDK 头文件里搜不到，
        //   最后是在 mfsensorgroup.dll 的字节里定位到相邻的已知 GUID 才确定。）
        Log("IMFAttributes[%s]: 没有属性 %s （hr=0x%08lX）", owner, guidText, (unsigned long)hr);
    }
}

void LogAttributeUnknownFailure(const char* owner, const GUID* key, REFIID riid, HRESULT hr) {
    char keyText[40] = {};
    GuidToString(*key, keyText);

    // 接口名认不出来就给 GUID 文本 —— 和 AttributeName 同一个原则：
    // 名字表可能不全，GUID 永远是准的。
    const char* known = InterfaceName(riid);
    char iidText[40] = {};
    if (known == nullptr) GuidToString(riid, iidText);

    const char* name = AttributeName(*key);
    if (name != nullptr) {
        Log("IMFAttributes[%s]: %s %s 找到了对象，但 QI %s 失败（hr=0x%08lX）", owner, name,
            keyText, known != nullptr ? known : iidText, (unsigned long)hr);
    } else {
        Log("IMFAttributes[%s]: %s 找到了对象，但 QI %s 失败（hr=0x%08lX）", owner, keyText,
            known != nullptr ? known : iidText, (unsigned long)hr);
    }
}

}  // namespace vcam
