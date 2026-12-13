namespace abi {
template<unsigned long long N> struct Converted { int value; };

int first_target;
int second_target;
int callback_a() { return 1; }
int callback_b() { return 2; }

template<int* P> struct Address { int value; };
template<int (*F)()> struct Callback { int value; };

// An int literal and an unsigned long long literal name the same specialization
// after conversion to the declared parameter, so their parameter encodings
// must be byte-identical. The following declaration is instantiated first to
// cover reversed publication order.
void converted_literal(Converted<7ULL>) {}
void converted_promoted(Converted<7>) {}

// Distinct same-named declaration targets keep distinct specializations.
void address_first(Address<&first_target>) {}
void address_second(Address<&second_target>) {}
void callback_first(Callback<&callback_a>) {}
void callback_second(Callback<&callback_b>) {}
}
