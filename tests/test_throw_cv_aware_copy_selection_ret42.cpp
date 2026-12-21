// Throw must select the same cv-qualified same-type constructor that semantic
// analysis diagnosed. A cv-less class-level view would pick the deleted
// non-const copy/move and emit a reference to a function with no body, while
// sema accepts the program because the viable const constructor wins.
struct ConstLvalueThrow {
    unsigned long long value;
    ConstLvalueThrow() : value(10) {}
    ConstLvalueThrow(ConstLvalueThrow&) = delete;
    ConstLvalueThrow(const ConstLvalueThrow& other) : value(other.value) {}
};

struct ConstXvalueThrow {
    long long value;
    ConstXvalueThrow() : value(20) {}
    ConstXvalueThrow(ConstXvalueThrow&&) = delete;
    ConstXvalueThrow(const ConstXvalueThrow& other) : value(other.value) {}
};

template <typename T>
struct TmplConstThrow {
    T value;
    TmplConstThrow() : value(12) {}
    TmplConstThrow(TmplConstThrow&) = delete;
    TmplConstThrow(const TmplConstThrow& other) : value(other.value) {}
};

int main() {
    int result = 0;
    try {
        ConstLvalueThrow source;
        const ConstLvalueThrow& operand = source;
        throw operand;
    } catch (const ConstLvalueThrow& caught) {
        result += static_cast<int>(caught.value);
    }
    try {
        ConstXvalueThrow source;
        throw static_cast<const ConstXvalueThrow&&>(source);
    } catch (const ConstXvalueThrow& caught) {
        result += static_cast<int>(caught.value);
    }
    try {
        TmplConstThrow<unsigned short> source;
        const TmplConstThrow<unsigned short>& operand = source;
        throw operand;
    } catch (const TmplConstThrow<unsigned short>& caught) {
        result += caught.value;
    }
    return result;
}
