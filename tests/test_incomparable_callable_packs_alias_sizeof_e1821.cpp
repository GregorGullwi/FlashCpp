template <class Signature>
struct Select;

template <class R, class... T>
struct Select<R (*)(T*...)> { int value; };

template <class R, class... T>
struct Select<R (*)(T&...)> { long long value; };

using Named = Select<int (*)()>;

int main() {
	return sizeof(Named);
}
