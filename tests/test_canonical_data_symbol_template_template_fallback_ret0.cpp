// Template-template variable-template arguments are not yet encodable by the
// canonical data-symbol path. The public entry points must fail closed to the
// compatibility symbol instead of throwing or publishing a malformed name.

namespace ns {
template <template <class> class TT>
long long holder = 1;

template <class T>
struct Wrap {
	T value;
};

long long *address() {
	return &holder<Wrap>;
}
}

int main() {
	return *ns::address() == 1 ? 0 : 1;
}
