template<class T> struct Leaf { T data; };
template<class T> struct Tag { short marker; };

using Number = long long;
using Nested = Leaf<short>;

int main() {
	Tag<const Number&> first;
	Tag<long long&&> second;
	Tag<const Nested&> nested;
	first.marker = 10;
	second.marker = 12;
	nested.marker = 20;
	if (!__is_same(Tag<const Number&>, Tag<const long long&>) ||
		!__is_same(Tag<const Nested&>, Tag<const Leaf<short>&>)) {
		return 1;
	}
	if (__is_same(Tag<Number>, Tag<const Number>) || __is_same(Tag<const Number>, Tag<volatile Number>)) {
		return 2;
	}
	if (__is_same(Tag<Number&>, Tag<Number&&>) || __is_same(Tag<Number&>, Tag<const Number&>)) {
		return 3;
	}
	if (__is_same(Tag<const Number*>, Tag<Number* const>) || __is_same(Tag<const Nested&>, Tag<Nested>)) {
		return 4;
	}
	return first.marker + second.marker + nested.marker == 42 ? 0 : 5;
}
