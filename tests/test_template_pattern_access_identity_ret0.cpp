// Access checks on template pattern bodies must not be memoized by the address
// of the body AST node. This regression covers a private member reached through
// friend grants, a protected member reached from a derived pattern, two
// independent class-template patterns with the same member name and signature,
// and a repeated normalization pass over the same pattern body.

template <typename T>
struct Reader;

template <typename T>
struct Peeker;

class Secret {
	int hidden;
protected:
	int shield;

	friend struct Reader<int>;
	friend struct Peeker<double>;

public:
	Secret(int initial) : hidden(initial), shield(initial + 1) {}
};

template <typename T>
struct Reader {
	int read(Secret& secret) { return secret.hidden; }
};

struct Base {
protected:
	int guard = 7;
};

template <typename T>
struct Peeker : Base {
	int read(Secret& secret) { return secret.shield + this->guard + static_cast<int>(sizeof(T)); }
};

int main() {
	Secret secret{41};
	Reader<int> first;
	Peeker<double> second;
	if (first.read(secret) != 41) {
		return 1;
	}
	if (second.read(secret) != 57) {
		return 2;
	}
	Reader<int> third;
	Peeker<double> fourth;
	if (third.read(secret) != 41) {
		return 3;
	}
	if (fourth.read(secret) != 57) {
		return 4;
	}
	return 0;
}
