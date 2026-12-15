// Deep chain: the deleted-state walk uses an explicit worklist, so growing
// logical nesting must not grow native stack usage. Run under the normal
// OS stack limit without raising ulimit.
struct Leaf {
	unsigned long long wide;
	unsigned short narrow;
	Leaf() : wide(0), narrow(0) {}
	Leaf(const Leaf&) = delete;
};
struct Node0 { unsigned int tag; Leaf next; };
struct Node1 { unsigned short tag; Node0 next; };
struct Node2 { unsigned int tag; Node1 next; };
struct Node3 { unsigned long long tag; Node2 next; };
struct Node4 { unsigned short tag; Node3 next; };
struct Node5 { unsigned int tag; Node4 next; };
struct Node6 { unsigned long long tag; Node5 next; };
struct Node7 { unsigned short tag; Node6 next; };
struct Node8 { unsigned int tag; Node7 next; };
struct Node9 { unsigned long long tag; Node8 next; };
struct Node10 { unsigned short tag; Node9 next; };
struct Node11 { unsigned int tag; Node10 next; };
struct Node12 { unsigned long long tag; Node11 next; };
struct Node13 { unsigned short tag; Node12 next; };
struct Node14 { unsigned int tag; Node13 next; };
struct Node15 { unsigned long long tag; Node14 next; };
struct Node16 { unsigned short tag; Node15 next; };
struct Node17 { unsigned int tag; Node16 next; };
struct Node18 { unsigned long long tag; Node17 next; };
struct Node19 { unsigned short tag; Node18 next; };
struct Node20 { unsigned int tag; Node19 next; };
struct Node21 { unsigned long long tag; Node20 next; };
struct Node22 { unsigned short tag; Node21 next; };
struct Node23 { unsigned int tag; Node22 next; };
struct Node24 { unsigned long long tag; Node23 next; };
struct Node25 { unsigned short tag; Node24 next; };
struct Node26 { unsigned int tag; Node25 next; };
struct Node27 { unsigned long long tag; Node26 next; };
struct Node28 { unsigned short tag; Node27 next; };
struct Node29 { unsigned int tag; Node28 next; };
struct Node30 { unsigned long long tag; Node29 next; };
struct Node31 { unsigned short tag; Node30 next; };
struct Node32 { unsigned int tag; Node31 next; };
struct Node33 { unsigned long long tag; Node32 next; };
struct Node34 { unsigned short tag; Node33 next; };
struct Node35 { unsigned int tag; Node34 next; };
struct Node36 { unsigned long long tag; Node35 next; };
struct Node37 { unsigned short tag; Node36 next; };
struct Node38 { unsigned int tag; Node37 next; };
struct Node39 { unsigned long long tag; Node38 next; };

int main() {
	return __is_constructible(Node39, const Node39&) ? 0 : 42;
}
