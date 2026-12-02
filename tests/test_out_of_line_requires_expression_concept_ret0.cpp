// Reduced non-std regression: a concept whose constraint-expression is a
// requires-expression is a genuine C++20 construct. Two in-class overloads
// constrained by two such concepts must stay distinct when their out-of-line
// definitions replay the same function signature.
struct HasFirstProbe {
	int first() const {
		return 10;
	}
};

struct HasSecondProbe {
	int second() const {
		return 20;
	}
};

template<class T> concept HasFirst = requires(T value) { value.first(); };
template<class T> concept HasSecond = requires(T value) { value.second(); };

template<class Tag>
struct RequiresExpressionOwner {
	template<class T> requires HasFirst<T> int dispatch(T value);
	template<class T> requires HasSecond<T> int dispatch(T value);
};

template<class Tag>
template<class V> requires HasFirst<V>
int RequiresExpressionOwner<Tag>::dispatch(V value) {
	return value.first() + static_cast<int>(sizeof(Tag));
}

template<class Tag>
template<class V> requires HasSecond<V>
int RequiresExpressionOwner<Tag>::dispatch(V value) {
	return value.second() + static_cast<int>(sizeof(Tag)) + 100;
}

int main() {
	RequiresExpressionOwner<char> owner;
	if (owner.dispatch(HasFirstProbe{}) != 11) {
		return 1;
	}
	return owner.dispatch(HasSecondProbe{}) == 121 ? 0 : 2;
}
