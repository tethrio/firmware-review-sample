# Sample firmware review

An example of how Tethrio Technologies reviews embedded firmware, done on our own code so it can be
published: [REVIEW.md](REVIEW.md) covers
[conveyor-counter-stm32f103](https://github.com/tethrio/conveyor-counter-stm32f103), STM32F103
firmware we wrote in 2019 for a production conveyor counting line.

The review found nine issues. Two buffer overruns in the camera parser are reproduced on a host
with AddressSanitizer in [proofs/camera_parser.c](proofs/camera_parser.c); the rest are traced in
the source. Each finding has a severity, the evidence level, and a specific fix, and the report ends
with a keep, repair or replace verdict.

A client review follows the same format, under NDA, on the client's code and, where we have the
hardware, with bench reproduction instead of host proofs.

Contact: connect@tethrio.com, https://tethrio.com

Follow Tethrio on [LinkedIn](https://www.linkedin.com/company/145337401/).
