#pragma once

#include <string>

namespace neurodragon::utils {

// RTX generation from an adapter description, e.g.
// "NVIDIA GeForce RTX 5070 Laptop GPU" -> 50, "NVIDIA RTX A4000" -> 30,
// "NVIDIA RTX PRO 6000 Blackwell" -> 50, "NVIDIA GeForce GTX 1080" -> 10,
// anything unrecognised -> 0 (the caller then keeps the mainline model build).
//
// Kept free of Windows headers on purpose: this is the one part of the model
// policy that can be exercised offline with a list of names.
int seriesFromDescription(std::string const& description);

} // namespace neurodragon::utils
