// The selection gate compares owner shapes before canonical specialization
// ids: a plain specialization is only comparable with another plain one and a
// member specialization only with another member one. Two member partials
// under one owner stay distinct, and a partial belonging to a different
// namespace's primary cannot be selected for an unrelated request.
struct Holder {
	template <class T>
	struct Inner {
		static constexpr int tag = 0;
	};

	template <class T>
	struct Inner<T*> {
		static constexpr int tag = 3;
	};

	template <class T>
	struct Inner<T&> {
		static constexpr int tag = 4;
	};
};

template <class T>
struct Plain {
	static constexpr int tag = 0;
};

template <>
struct Plain<int*> {
	static constexpr int tag = 7;
};

template <class T>
struct Plain<T&> {
	static constexpr int tag = 8;
};

namespace alpha {
template <class T>
struct Shape {
	static constexpr int tag = 0;
};

template <class T>
struct Shape<T*> {
	static constexpr int tag = 31;
};
}

namespace beta {
template <class T>
struct Shape {
	static constexpr int tag = 0;
};

template <class T>
struct Shape<T&> {
	static constexpr int tag = 32;
};
}

int main() {
	// Plain exact and plain partial selection.
	if (Plain<int*>::tag != 7 || Plain<long&>::tag != 8 || Plain<long>::tag != 0) {
		return 1;
	}
	// Two member specializations under one owner, plus the unselected primary.
	if (Holder::Inner<int*>::tag != 3 || Holder::Inner<int&>::tag != 4) {
		return 2;
	}
	if (Holder::Inner<long>::tag != 0) {
		return 3;
	}
	// A partial under a different primary cannot cross-select.
	if (alpha::Shape<long long*>::tag != 31 || beta::Shape<unsigned short&>::tag != 32) {
		return 4;
	}
	if (alpha::Shape<unsigned short&>::tag != 0 || beta::Shape<long long*>::tag != 0) {
		return 5;
	}
	return 0;
}
