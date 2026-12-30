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

// Where the key is, as a Linux input event code. Windows has the same codes, except for the extended keys.
inline quint32 keyPosition(quint32 scan) {
    if (scan < kScanOffset) return 0;
    scan -= kScanOffset;
#ifdef Q_OS_WIN
    constexpr struct {
        quint32 scan, code;
    } extended[] = {{0x11c, 96},  {0x11d, 97},  {0x135, 98},  {0x138, 100}, {0x147, 102}, {0x148, 103},
                    {0x149, 104}, {0x14b, 105}, {0x14d, 106}, {0x14f, 107}, {0x150, 108}, {0x151, 109},
                    {0x152, 110}, {0x153, 111}, {0x15b, 125}, {0x15c, 126}};
    if (scan >= 0x100) {
        for (const auto &key : extended)
            if (key.scan == scan) return key.code;
        return 0;
    }
#endif
    return scan;
}

// A letter of another alphabet as the Latin one that a US layout has on the same key, so that key bindings
// work with any layout. Other keys stay as they are.
inline int latinKey(int key, quint32 scan) {
    scan -= kScanOffset;
    constexpr struct {
        quint32 first;
        std::string_view letters;
    } rows[] = {{16, "QWERTYUIOP"}, {30, "ASDFGHJKL"}, {44, "ZXCVBNM"}};
    // Greek has ; on Q, and Hebrew has / on Q and ' on W.
    const bool sign = (scan == 16 && (key == ';' || key == '/')) || (scan == 17 && key == '\'');
    if (!sign && (key >= Qt::Key_Escape || QChar::script(uint(key)) <= QChar::Script_Latin)) return key;
    for (const auto &[first, letters] : rows)
        if (scan >= first && scan - first < letters.size()) return letters[scan - first];
    return key;
}
