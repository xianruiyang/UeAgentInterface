# T54 Audio command authority

Select MetaSound Source, Sound Cue or Texture Graph in the destination folder. Open its creation draft, optionally edit the graph and commit with `asset.apply`. Explicit compiled-state operations remain `metasound.graph.compile_settle` and `sound_cue.graph.compile_settle`. The native providers own graph initialization and validation.

Terminal success requires applicable native settle and independent persisted
readback. Prewrite failure leaves no residue; unknown state is reconciled.
Cleanup is bounded to owned fixtures and independently verified.
