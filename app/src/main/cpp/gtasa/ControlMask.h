#pragma once

namespace WorldRPG::Game {

// Applies toggleControl / toggleAllControls to the local player's input. Binds the CPad getter slots in
// libGTASA's GOT (the HardwareMouse mechanism, all or nothing) so every caller that reaches a getter through the
// PLT sees shared/ControlToggles masked values. Touch widgets, a hardware keyboard, a gamepad and the hardware
// mouse all end in those getters. Returns false, and masks nothing, when a slot does not match GTA 2.10.
bool InstallControlMask();
bool ControlMaskReady();

// On-screen custom vehicle controls. Applied to both GTA's CPad PLT slots (when in a vehicle)
// and outbound vehicle sync so multi-touch controls work seamlessly without native widget conflicts.
void SetVirtualSteering(int value);
int VirtualSteering();
void SetVirtualAccelerate(int value);
int VirtualAccelerate();
void SetVirtualBrake(int value);
int VirtualBrake();
void SetVirtualHandBrake(bool pressed);
bool VirtualHandBrake();
void SetVirtualHorn(bool pressed);
bool VirtualHorn();
void SetVirtualExitVehicle(bool pressed);
bool VirtualExitVehicle();
void TriggerVirtualEnterVehicle();
bool ConsumeVirtualEnterVehiclePulse();
void SetVirtualWalk(int x, int y);
int VirtualWalkX();
int VirtualWalkY();
void SetVirtualOnFootActions(bool sprint, bool jump, bool attack, bool duck, bool aim);
bool VirtualSprint();
bool VirtualJump();
bool VirtualAttack();
bool VirtualDuck();
bool VirtualAim();
void SetSteeringArrowsEnabled(bool enabled);
bool SteeringArrowsEnabled();

}  // namespace WorldRPG::Game
