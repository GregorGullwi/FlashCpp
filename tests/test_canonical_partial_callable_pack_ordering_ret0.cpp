template <class Signature>
struct BareFirst;

template <class R, class... T>
struct BareFirst<R (*)(T...)> {
	static constexpr int selected = 1;
};

template <class R, class... T>
struct BareFirst<R (*)(T*...)> {
	static constexpr int selected = 2;
};

template <class R, class T>
struct BareFirst<R (*)(T*)> {
	static constexpr int selected = 3;
};

template <class Signature>
struct WrappedFirst;

template <class R, class... T>
struct WrappedFirst<R (*)(T*...)> {
	static constexpr int selected = 2;
};

template <class R, class... T>
struct WrappedFirst<R (*)(T...)> {
	static constexpr int selected = 1;
};

template <class R, class T>
struct WrappedFirst<R (*)(T*)> {
	static constexpr int selected = 3;
};

template <class Signature>
struct QualifiedPack;

template <class R, class... T>
struct QualifiedPack<R (*)(T*...)> {
	static constexpr int selected = 1;
};

template <class R, class... T>
struct QualifiedPack<R (*)(const T*...)> {
	static constexpr int selected = 2;
};

struct Record {};

using MixedPointers = int (*)(short*, const long long*, Record**);
using Empty = int (*)();
using MixedParameters = int (*)(short*, long long);
using SinglePointer = int (*)(Record*);
using ConstPointers = int (*)(const short*, const Record*);

static_assert(BareFirst<MixedPointers>::selected == 2);
static_assert(WrappedFirst<MixedPointers>::selected == 2);
static_assert(BareFirst<Empty>::selected == 2);
static_assert(WrappedFirst<Empty>::selected == 2);
static_assert(BareFirst<MixedParameters>::selected == 1);
static_assert(WrappedFirst<MixedParameters>::selected == 1);
static_assert(BareFirst<SinglePointer>::selected == 3);
static_assert(WrappedFirst<SinglePointer>::selected == 3);
static_assert(QualifiedPack<ConstPointers>::selected == 2);
static_assert(QualifiedPack<Empty>::selected == 2);
static_assert(QualifiedPack<MixedPointers>::selected == 1);

int main() {
	return BareFirst<MixedPointers>::selected + WrappedFirst<MixedPointers>::selected +
		BareFirst<Empty>::selected + WrappedFirst<Empty>::selected +
		BareFirst<MixedParameters>::selected + WrappedFirst<MixedParameters>::selected +
		BareFirst<SinglePointer>::selected + WrappedFirst<SinglePointer>::selected +
		QualifiedPack<ConstPointers>::selected + QualifiedPack<Empty>::selected + QualifiedPack<MixedPointers>::selected - 21;
}
