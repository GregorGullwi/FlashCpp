struct Left {};
struct Right {};
struct Indirect : Right {};
struct Derived : Left, Indirect {};

int pick(Left*);
int pick(Right*);

int main() {
	Derived value;
	return pick(&value);
}
