#pragma once
#include <QChar>
#include <Qt>
#include <string_view>

// Native scan codes count from here: XKB adds 8 to the kernel's codes. Windows has the same ones for these keys.
#ifdef Q_OS_WIN
inline constexpr quint32 kScanOffset = 0;
#else
inline constexpr quint32 kScanOffset = 8;
#endif

// A letter of another alphabet as the Latin one that a US layout has on the same key, so that key bindings
// work with any layout. Other keys stay as they are.
inline int latinKey(int key, quint32 scan) {
    scan -= kScanOffset;
    constexpr struct { quint32 first; std::string_view letters; } rows[] = {{16, "QWERTYUIOP"}, {30, "ASDFGHJKL"}, {44, "ZXCVBNM"}};
    // Greek has ; on Q, and Hebrew has / on Q and ' on W.
    const bool sign = (scan == 16 && (key == ';' || key == '/')) || (scan == 17 && key == '\'');
    if (!sign && (key >= Qt::Key_Escape || QChar::script(uint(key)) <= QChar::Script_Latin)) return key;
    for (const auto &[first, letters] : rows)
        if (scan >= first && scan - first < letters.size()) return letters[scan - first];
    return key;
}
