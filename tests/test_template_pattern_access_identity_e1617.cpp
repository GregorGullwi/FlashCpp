// Two independent template patterns are both checked. Reader is a friend and
// compiles; Intruder has the same member name and parameter shape but no friend
// grant, so its pattern body must still produce one access-control diagnostic.
// The exact DiagnosticId multiset is encoded in the filename.

template <typename T>
struct Reader;

class Secret {
	int hidden;
	friend struct Reader<int>;

public:
	Secret() : hidden(4) {}
};

template <typename T>
struct Reader {
	int read(Secret& secret) { return secret.hidden; }
};

template <typename T>
struct Intruder {
	int read(Secret& secret) { return secret.hidden; }
};

int main() {
	Secret secret;
	Reader<int> reader;
	Intruder<int> intruder;
	return reader.read(secret) + intruder.read(secret);
}
