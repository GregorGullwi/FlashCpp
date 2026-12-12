struct Payload { long long words[3]; };

namespace source {
template<class T> struct Select {
	using type = T;
	char tag;
};
}

struct Direct : source::Select<Payload>::type {};

template<class T> struct Pattern : source::Select<Payload>::type {};
template<> struct Pattern<int> : source::Select<Payload>::type {};
template<class T> struct Pattern<T*> : source::Select<Payload>::type {};
template<class T> struct Deferred : source::Select<T>::type {};

int main() {
	if (sizeof(Direct) != sizeof(Payload)) {
		return 1;
	}
	if (sizeof(Pattern<char>) != sizeof(Payload)) {
		return 2;
	}
	if (sizeof(Pattern<int>) != sizeof(Payload)) {
		return 3;
	}
	if (sizeof(Deferred<Payload>) != sizeof(Payload)) {
		return 4;
	}
	if (sizeof(Pattern<int*>) != sizeof(Payload)) {
		return 5;
	}
	return 42;
}
