namespace abi_vbase_ctor {
struct Root {
	long long value;
	explicit Root(long long initial);
};

struct Left : virtual Root {
	long long left;
	Left(short a, double b, long long c, int d);
	Left(short a, long long b, ...);
};

Root::Root(long long initial) : value(initial) {}

Left::Left(short a, double b, long long c, int d) : Root(a), left(static_cast<long long>(b) + c + d) {}

Left::Left(short a, long long b, ...) : Root(a), left(b) {}

struct TemplateRoot {
	long long value;
	TemplateRoot();
};

TemplateRoot::TemplateRoot() : value(5) {}

template<class T>
struct Box : virtual TemplateRoot {
	T tag;
	explicit Box(T value) : tag(value) {}
};

int exercise() {
	Left fixed(2, 4.0, 8LL, 16);
	Left variadic(static_cast<short>(3), 9LL);
	Box<short> box(17);
	return static_cast<int>(fixed.value + fixed.left + variadic.value + variadic.left + box.value + box.tag);
}
}
