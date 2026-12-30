#include "cemurules.h"
#include <QRegularExpression>
#include <cmath>

namespace {
// Arithmetic with the variables of a pack. Conditions are worked out in whole numbers, as in Cemu.
class Expression {
public:
    Expression(const QString &text, const CemuRules::Values &values, bool whole)
        : text(text), values(values), whole(whole) {}

    bool evaluate(double &result) {
        result = parse(0, 0);
        skip();
        return good && at == text.size() && std::isfinite(result);
    }

private:
    void skip() {
        while (at < text.size() && text[at].isSpace()) ++at;
    }
    bool take(QLatin1StringView symbol) {
        if (!QStringView(text).mid(at).startsWith(symbol)) return false;
        at += symbol.size();
        return true;
    }
    double number(double value) const { return whole ? std::trunc(value) : value; }

    double parse(int least, int depth) {
        if (depth > 64) good = false;
        skip();
        if (!good || at == text.size()) return good = false, 0;
        double left;
        if (take(QLatin1StringView("("))) {
            left = parse(0, depth + 1);
            skip();
            good = good && take(QLatin1StringView(")"));
        } else if (take(QLatin1StringView("-"))) left = -parse(4, depth + 1);
        else if (take(QLatin1StringView("+"))) left = parse(4, depth + 1);
        else left = atom();
        static constexpr struct {
            const char *symbol;
            int precedence;
        } operators[] = {{"==", 1}, {"!=", 1}, {"<=", 1}, {">=", 1}, {"<", 1},
                         {">", 1},  {"+", 2},  {"-", 2},  {"*", 3},  {"/", 3}};
        while (good) {
            skip();
            int index = 0;
            const auto rest = QStringView(text).mid(at);
            while (index < 10 && !rest.startsWith(QLatin1StringView(operators[index].symbol))) ++index;
            if (index == 10 || operators[index].precedence < least) break;
            const QLatin1StringView symbol(operators[index].symbol);
            at += symbol.size();
            const double right = parse(operators[index].precedence + 1, depth + 1);
            const bool same = std::abs(left - right) <= 1e-10;
            switch (index) {
            case 0: left = same; break;
            case 1: left = !same; break;
            case 2: left = left <= right; break;
            case 3: left = left >= right; break;
            case 4: left = left < right; break;
            case 5: left = left > right; break;
            case 6: left += right; break;
            case 7: left -= right; break;
            case 8: left *= right; break;
            default:
                if (right == 0) good = false;
                else left = number(left / right);
            }
        }
        return left;
    }

    double atom() {
        // A number that starts with a zero and has no point is hexadecimal too, as in Cemu.
        static const QRegularExpression name(R"(\$?[A-Za-z_]\w*|\$\w+)"), hex("0[xX]?([0-9A-Fa-f]+)(?![.\\w])"),
            decimal(R"(\d+(\.\d*)?([eE][+-]?\d+)?)");
        const auto match = [this](const QRegularExpression &pattern) {
            const auto found =
                pattern.match(text, at, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
            if (found.hasMatch()) at = found.capturedEnd();
            return found;
        };
        if (const auto found = match(name); found.hasMatch()) {
            const auto value = values.constFind(found.captured());
            good = good && value != values.cend();
            return good ? number(*value) : 0;
        }
        bool valid = false;
        double value = 0;
        if (const auto found = match(hex); found.hasMatch()) value = double(found.captured(1).toLongLong(&valid, 16));
        else if (const auto plain = match(decimal); plain.hasMatch()) value = plain.captured().toDouble(&valid);
        good = good && valid;
        return number(value);
    }

    const QString &text;
    const CemuRules::Values &values;
    const bool whole;
    qsizetype at = 0;
    bool good = true;
};

// The line without its comment, which a quote can hold the signs of.
QString uncommented(const QString &line) {
    bool quoted = false;
    for (qsizetype i = 0; i < line.size(); ++i) {
        if (line[i] == '"') quoted = !quoted;
        else if (!quoted && (line[i] == '#' || line[i] == ';')) return line.first(i);
    }
    return line;
}
} // namespace

QString CemuRules::read(const QByteArray &source) {
    static const QRegularExpression variable(R"(^(\$[A-Za-z0-9_]+)\s*(?::.*)?$)");
    struct Section {
        QString name;
        int line;
        QMap<QString, QString> options; // By lowercase name. The first of two counts.
        QList<std::pair<QString, QString>> values;
    };
    QList<Section> sections;
    QString text = QString::fromUtf8(source);
    if (text.startsWith(QChar(0xFEFF))) text.remove(0, 1);
    int number = 0;
    for (const auto &raw : text.split(QRegularExpression("\r\n|\r|\n"))) {
        ++number;
        const QString line = uncommented(raw).trimmed();
        if (line.startsWith('[')) {
            sections << Section{line.mid(1).section(']', 0, 0).trimmed().toLower(), number, {}, {}};
            continue;
        }
        const qsizetype equals = line.indexOf('=');
        if (equals < 1 || sections.isEmpty()) continue;
        const QString key = line.first(equals).trimmed();
        QString value = line.mid(equals + 1).trimmed();
        if (value.startsWith('"')) {
            if (value.size() < 2 || !value.endsWith('"')) continue;
            value = value.sliced(1, value.size() - 2);
        }
        auto &section = sections.last();
        if (key.startsWith('$')) {
            const auto name = variable.match(key);
            if (!name.hasMatch()) return QString("Invalid variable %1 in line %2 of rules.txt").arg(key).arg(number);
            section.values.append({name.captured(1), value});
        } else if (!section.options.contains(key.toLower())) section.options[key.toLower()] = value;
    }

    // A value can use those above it in its own section.
    const auto evaluate = [](const Section &section, Values &values) -> QString {
        for (const auto &[name, value] : section.values) {
            double result;
            if (!Expression(value, values, false).evaluate(result))
                return QString("Cannot work out %1 = %2, below line %3 of rules.txt")
                    .arg(name, value)
                    .arg(section.line);
            if (!values.contains(name)) values[name] = result;
        }
        return {};
    };
    for (const auto &section : sections) {
        QString problem;
        if (section.name == "definition") {
            name = section.options.value("name");
            titles = section.options.value("titleids");
            const QString version = section.options.value("version");
            conditional = version.isEmpty() || version.toInt() >= 5;
        } else if (section.name == "default") {
            defaults.clear();
            problem = evaluate(section, defaults);
        } else if (section.name == "preset") {
            if (!section.options.contains("name")) continue; // Cemu skips it too.
            const QString category = section.options.value("category");
            Preset preset{section.options["name"],
                          section.options.contains("category") ? section.options.value("condition") : QString(),
                          section.options.value("default").toInt() != 0,
                          {}};
            problem = evaluate(section, preset.values);
            auto entry = std::ranges::find(categories, category, &Category::name);
            if (entry == categories.end()) entry = categories.insert(categories.end(), {category, {}});
            entry->presets << int(presets.size());
            presets << preset;
        } else if (section.name == "control") refresh = section.options.value("vsyncfrequency");
        else if (section.name == "textureredefine") textures = true;
        else if (section.name == "outputshader") output = true;
        if (!problem.isEmpty()) return problem;
    }
    if (conditional) {
        for (const auto &preset : presets)
            for (const auto &variable : preset.values.keys())
                if (!defaults.contains(variable))
                    return QString("%1 of the preset %2 has no value under [Default] in rules.txt")
                        .arg(variable, preset.name);
    } else {
        defaults.clear();
        for (auto &preset : presets) preset.condition.clear();
    }
    Choice first;
    return choose({}, first);
}

QString CemuRules::choose(const QList<int> &wanted, Choice &choice) const {
    choice = {};
    // Those that the pack marks, before any is hidden.
    for (int i = 0; i < categories.size(); ++i) {
        const auto &ids = categories[i].presets;
        const auto marked = std::ranges::find_if(ids, [this](int id) { return presets[id].standard; });
        const int first = marked == ids.end() ? ids.first() : *marked;
        choice.chosen << (ids.contains(wanted.value(i, -1)) ? wanted[i] : first);
        choice.standard << first;
    }
    choice.visible.fill(true, presets.size());
    const QList<int> preferred = choice.standard;

    // The visible ones go first, then the hidden ones, then the defaults.
    const auto update = [&]() -> QString {
        const auto collect = [&] {
            Values values = defaults;
            for (const bool visible : {false, true}) {
                QList<int> chosen = choice.chosen;
                std::ranges::sort(chosen, std::greater()); // The first in the file counts, so it goes last.
                for (const int id : chosen)
                    if (choice.visible[id] == visible) values.insert(presets[id].values);
            }
            return values;
        };
        choice.values = collect();
        QList<bool> visible;
        for (const auto &preset : presets) {
            double result = 1;
            if (!preset.condition.isEmpty() && !Expression(preset.condition, choice.values, true).evaluate(result))
                return QString("Cannot work out the condition \"%1\" of the preset %2 in rules.txt")
                    .arg(preset.condition, preset.name);
            visible << (result != 0);
        }
        choice.visible = visible;
        choice.values = collect();
        return {};
    };
    // One choice can hide another, so it goes on until nothing moves. Conditions can also chase each other for ever.
    for (int round = 0;; ++round) {
        if (round == 100) return "The conditions of the presets in rules.txt contradict each other";
        const auto before = choice.visible;
        if (const QString problem = update(); !problem.isEmpty()) return problem;
        // A choice is hidden for good only once the others no longer change what is visible.
        if (choice.visible != before) continue;
        bool moved = false;
        for (int i = 0; i < categories.size(); ++i) {
            int first = -1;
            for (const int id : categories[i].presets)
                if (choice.visible[id] && (first < 0 || presets[id].standard)) first = id;
            if (first < 0) continue; // A category without a visible preset keeps its choice.
            choice.standard[i] = first;
            if (choice.visible[choice.chosen[i]]) continue;
            choice.chosen[i] = first;
            moved = true;
        }
        if (!moved) break;
        // From the start again, so that the same choice comes to the same result when it is read back.
        choice.visible.fill(true);
        choice.standard = preferred;
    }
    if (!refresh.isEmpty()) {
        double rate;
        if (!Expression(refresh, choice.values, false).evaluate(rate) || rate >= 1001)
            return QString("Cannot use vsyncFrequency = %1 in rules.txt").arg(refresh);
        choice.refresh_hz = rate >= 1 ? int(rate) : 0;
    }
    return {};
}
