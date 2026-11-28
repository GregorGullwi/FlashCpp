template <class Signature>
struct Select;

template <class R, class... T>
struct Select<R (*)(T*...)> {};

template <class R, class... T>
struct Select<R (*)(T&...)> {};

using Named = Select<int (*)()>;
typedef Select<short (*)()> LegacyNamed;
Select<long long (*)()> const* direct = nullptr;

int main() {
	Named* named = nullptr;
	LegacyNamed* legacy = nullptr;
	return direct != nullptr || named != nullptr || legacy != nullptr;
}
