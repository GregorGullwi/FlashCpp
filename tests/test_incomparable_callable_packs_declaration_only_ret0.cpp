// Declaration-only uses may name an incomplete specialization. Incomparable
// callable-pack partials must not be ranked until a use requires completion.

template<class Signature>
struct Select;

template<class R, class... T>
struct Select<R (*)(T*...)> {
	static constexpr int value = 1;
};

template<class R, class... T>
struct Select<R (*)(T&...)> {
	static constexpr int value = 2;
};

Select<int (*)()> return_value();
void take_value(Select<int (*)()> value);
extern Select<int (*)()> extern_object;

int main() {
	Select<int (*)()>* pointer = nullptr;
	return pointer == nullptr ? 0 : 1;
}
