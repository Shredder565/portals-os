//! portals_term: the terminal screen engine of Portals Terminal.
//!
//! The pure-Rust core is in `term`; with the `python` feature this crate is
//! also the Python extension module `_portals_term` (see `python.rs`), used by
//! `portals/terminal/backend.py` when it is installed.

pub mod term;

#[cfg(feature = "python")]
mod python;

#[cfg(test)]
mod tests;
