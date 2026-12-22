"""
SDR Module

Receivers: owx_engine (owxrx, RTL-SDR and Airspy), ka9q_receiver (KA9Q radio),
airspy_receiver (Airspy legacy single-sonde path). Modules are imported where
they are used, so loading one backend does not pull in the others.
"""
