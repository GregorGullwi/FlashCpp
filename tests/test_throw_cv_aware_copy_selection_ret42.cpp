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
    TmplConstThrow() : value(4) {}
    TmplConstThrow(TmplConstThrow&) = delete;
    TmplConstThrow(const TmplConstThrow& other) : value(other.value) {}
};

// A class lvalue thrown from inside an active catch is first materialized into
// a synthetic local. That local's copy initializes the exception object, so it
// must consume the published operand cv as well.
struct ConstLvalueInCatchThrow {
    unsigned long long value;
    ConstLvalueInCatchThrow() : value(8) {}
    ConstLvalueInCatchThrow(ConstLvalueInCatchThrow&) = delete;
    ConstLvalueInCatchThrow(const ConstLvalueInCatchThrow& other) : value(other.value) {}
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
    try {
        try {
            throw 3;
        } catch (int) {
            ConstLvalueInCatchThrow source;
            const ConstLvalueInCatchThrow& operand = source;
            throw operand;
        }
    } catch (const ConstLvalueInCatchThrow& caught) {
        result += static_cast<int>(caught.value);
    }
    return result;
}
