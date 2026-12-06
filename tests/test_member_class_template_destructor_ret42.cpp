int trace = 0;

template<class Outer>
struct Owner {
	template<class Inner>
	struct Item {
		~Item() noexcept {
			const Outer left = outer;
			const Inner right = inner;
			trace = trace * 3 + static_cast<int>(left + right);
		}
		Outer outer;
		Inner inner;
	};

	template<class Inner>
	struct Item<Inner*> {
		~Item() { trace += static_cast<int>(outer + inner); }
		Outer outer;
		Inner inner;
	};

	template<class Inner>
	struct ShapeOnly {
		~ShapeOnly() { typename Inner::missing value; }
		Inner value;
	};
};

static_assert(sizeof(Owner<int>::ShapeOnly<short>) == sizeof(short));

template<int Depth>
struct ItemAlias {
	using type = typename ItemAlias<Depth - 1>::type;
};

template<>
struct ItemAlias<0> {
	using type = Owner<short>::Item<long long*>;
};

int main() {
	{
		Owner<long long>::Item<short> first{4, 2};
		Owner<int>::Item<long long> second{2, 3};
		if (trace != 0) {
			return 1;
		}
	}
	if (trace != 21) {
		return 2;
	}
	try {
		ItemAlias<32>::type specialized{20, 1};
		throw 7;
	} catch (int) {
	}
	if (trace != 42) {
		return 3;
	}
	trace = 0;
	using HeapItem = Owner<unsigned long>::Item<unsigned short>;
	const HeapItem* heap = new HeapItem{23, 19};
	delete heap;
	return trace;
}
