// generated from bindings/bindings_frame_controller.json
static const char* FRAME_BINDING_JSON = R"JSON(
{
   "alias_info" : {},
   "bindings" : {
      "/actions/default" : {
         "chords" : [],
         "haptics" : [
            { "output" : "/actions/default/out/haptic", "path" : "/user/hand/left/output/haptic" },
            { "output" : "/actions/default/out/haptic", "path" : "/user/hand/right/output/haptic" }
         ],
         "poses" : [
            { "output" : "/actions/default/in/pose", "path" : "/user/hand/left/pose/tip" },
            { "output" : "/actions/default/in/pose", "path" : "/user/hand/right/pose/tip" },
            { "output" : "/actions/default/in/grippose", "path" : "/user/hand/left/pose/handgrip" },
            { "output" : "/actions/default/in/grippose", "path" : "/user/hand/right/pose/handgrip" }
         ],
         "skeleton" : [
            { "output" : "/actions/default/in/skeletonrighthand", "path" : "/user/hand/right/input/skeleton/right" },
            { "output" : "/actions/default/in/skeletonlefthand", "path" : "/user/hand/left/input/skeleton/left" }
         ],
         "sources" : [
            { "inputs" : { "pull" : { "output" : "/actions/default/in/squeeze" } }, "mode" : "trigger", "path" : "/user/hand/left/input/grip" },
            { "inputs" : { "pull" : { "output" : "/actions/default/in/squeeze" } }, "mode" : "trigger", "path" : "/user/hand/right/input/grip" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/grip" } }, "mode" : "button", "path" : "/user/hand/left/input/grip" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/grip" } }, "mode" : "button", "path" : "/user/hand/right/input/grip" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/trigger" } }, "mode" : "button", "path" : "/user/hand/left/input/trigger",
              "parameters" : { "click_activate_threshold" : "0.7", "click_deactivate_threshold" : "0.65", "haptic_amplitude" : "0" } },
            { "inputs" : { "click" : { "output" : "/actions/default/in/trigger" } }, "mode" : "button", "path" : "/user/hand/right/input/trigger",
              "parameters" : { "click_activate_threshold" : "0.7", "click_deactivate_threshold" : "0.65", "haptic_amplitude" : "0" } },
            { "inputs" : { "click" : { "output" : "/actions/default/in/trigger" } }, "mode" : "button", "path" : "/user/hand/right/input/bumper" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/joystickclick" }, "position" : { "output" : "/actions/default/in/joystick" } }, "mode" : "joystick", "path" : "/user/hand/left/input/thumbstick" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/joystickclick" }, "position" : { "output" : "/actions/default/in/joystick" } }, "mode" : "joystick", "path" : "/user/hand/right/input/thumbstick" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/abuttonright" } }, "mode" : "button", "path" : "/user/hand/right/input/a" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonright" } }, "mode" : "button", "path" : "/user/hand/right/input/b" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonright" } }, "mode" : "button", "path" : "/user/hand/right/input/x" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonright" } }, "mode" : "button", "path" : "/user/hand/right/input/y" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/abuttonleft" } }, "mode" : "button", "path" : "/user/hand/left/input/dpad_down" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonleft" } }, "mode" : "button", "path" : "/user/hand/left/input/dpad_up" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonleft" } }, "mode" : "button", "path" : "/user/hand/left/input/dpad_left" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/bbuttonleft" } }, "mode" : "button", "path" : "/user/hand/left/input/dpad_right" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/systembutton" } }, "mode" : "button", "path" : "/user/hand/left/input/view" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/systembutton" } }, "mode" : "button", "path" : "/user/hand/right/input/menu" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/thumbresttouchleft" } }, "mode" : "button", "path" : "/user/hand/left/input/thumbrest" },
            { "inputs" : { "click" : { "output" : "/actions/default/in/thumbresttouchright" } }, "mode" : "button", "path" : "/user/hand/right/input/thumbrest" }
         ]
      }
   },
   "controller_type" : "frame_controller",
   "description" : "HOTD Scarlet Dawn VR Gun - Steam Frame (VIEW / MENU = START, left GRIP = graphics)",
   "name" : "HOTD VR Gun - Steam Frame",
   "options" : {},
   "simulated_actions" : []
}
)JSON";
